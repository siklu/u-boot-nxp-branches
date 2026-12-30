/*
 * mx6ullevk_siklu_pcb19x_linux.c
 *
 *  Created on: Dec 17, 2017
 *      Author: edwardk
 *
 *      All functionality relates to boot linux kernel
 *
 *
 */

#ifndef CONFIG_SPL_BUILD

#include <common.h>
#include <command.h>
#include <version.h>
#include <libfdt.h>
#include <fdt_support.h>
#include <asm/io.h>
#include <linux/errno.h>
#include <linux/compiler.h>

#include "siklu_def.h"
#include "siklu_api.h"

extern uint32_t get_nand_part_offset_by_name(const char* name);
extern int env_save(void);


// #define BOOT_DEBUG

#ifdef BOOT_DEBUG
static inline int _run_command(const char *cmd, int flag)
{
	int rc;
	printf(" *** Run command:    \"%s\"\n", cmd);
	rc = run_command(cmd, flag);
	printf(" ***                  rc %d\n", rc);
	return rc;

}
# define debugp printf

#else
# define _run_command(a,b) run_command(a,b)
# define debugp(fmt, a...)
#endif

DECLARE_GLOBAL_DATA_PTR;
// put in mind - NXP uboot uses virtual memory map.
// system RAM starts from address 0x80000000
#define BOOT_FROM_IMAGE_IN_ENV    (-1)
#define ADDR_IN_RAM4ACTIVE_UIMAGE 0x85000000
#define MAX_ACTIVE_UIMAGE_SIZE    35000000 /* 35M    Current partition layout creates
    vol_uimage0 located on mtd4    and      vol_uimage1 located on mtd6
    with size 39616512 bytes, where mtd4/6 partition size is 0x2800000 = 41943040 bytes
    siklu_remarkM42
*/

#define KERNEL_ADDR_STR      "80000000"   // address to copy kernel from uimage
#define KERNEL_ADDR_HEX     0x80000000   // address where booter founds the kernel (same above)

#define RAMD_ADDR           0x82000000 // address to copy RAMD from uimage
#define RAMD_MAX_SIZE		 0x2000000  // 32 MB max?

#define DTB_ADDR_STR		 "84000000" //
#define DTB_ADDR_HEX		0x84000000 //

#define UBIFS_DEFAULT_VERSION	"4" 	// PORTF-1182

extern int seeprom_get_assembly_type_v1(char* assembly); // siklu_remarkM24

static ulong ramd_addr = RAMD_ADDR;

extern void siklu_wait_user4prevent_card_reboot(void);

#ifdef CONFIG_SIKLU_BOARD


/*
 * returns:     1 - required update environment
 *              0 - no need update
 *
 */
static int siklu_boot_process_control(void)
{
    int rc = 0;
    const char* primary_image = env_get("SK_primary_image");
    // preset by default "SK_primary_image" environment
    if (!primary_image)
    {
        printf("%s() SK_primary_image isn't set! restore it\n", __func__);
        env_set("SK_primary_image", "0");
        return 1;
    }
    else
    {
        if (!((primary_image[0] == '0') || (primary_image[0] == '1')))
        {
            printf("%s() Error \"SK_primary_image\" value %s. restore default\n", __func__, primary_image);
            env_set("SK_primary_image", "0");
            primary_image = env_get("SK_primary_image");
            rc = 1;
        }
    }

    /* check presence "SK_bist" mutual environment variable
      * if it presence with value '1' or '2'  configure sbist mode
      */
    const char* mut_bist = env_get(SIKLU_BIST_MUT_ENVIRONMENT_NAME); // string presences in mutual environment
    const char *uboot_bist = env_get(SIKLU_BIST_ENVIRONMENT_NAME);// string presences in regular uboot environment
    if ((mut_bist)&&(!uboot_bist) && ( ((strcmp (mut_bist, "1") == 0)) || (strcmp (mut_bist, "2") == 0))) {
        // we fall here if bist mode set in mutual environment but doesn't set un regular environment
    	// this occurs only in the case that bist mode configured via hwtest utility!
        char cmd[100];
    	printf("The System enters BIST mode due to SW demand\n"); // siklu_remark002
        sprintf(cmd, "sbist %s", mut_bist);
        rc = run_command(cmd, 0);
        // now we should remove BIST flag from mutual environment
        env_set(SIKLU_BIST_MUT_ENVIRONMENT_NAME, NULL);
    }

    // check presents an value of "SK_try_count" variable
    const char *try_count = env_get("SK_try_count");
    if (!try_count)
    {
        // regular boot process, no need swap
        return 0;
    }
    if (*try_count == '0')
    {
        // need swap when the value reach ZERO!
        printf("SK_try_count reaches 0, swap partitions\n");
        if (primary_image[0] == '0')
        {
            env_set("SK_primary_image", "1");
        }
        else if (primary_image[0] == '1')
        {
            env_set("SK_primary_image", "0");
        }
        // delete the environment
        env_set("SK_try_count", NULL);
        rc = 1;
    }
    else
    {
#define MAX_MUT_ENV_STRING_SIZE 50
        // decrement try_count
        char new_try_count[MAX_MUT_ENV_STRING_SIZE];
        *new_try_count = *try_count - 1;
        *(new_try_count + 1) = 0;
        env_set("SK_try_count", new_try_count);
        rc = 1;
    }

     return rc;
}


int siklu_board_late_init_env(void)
{

	siklu_boot_process_control();
	env_save();
	return 0;
}


/*
 * If the root node of the DTB has a "model" property, show it.
 * Then call checkboard().
 */
int show_board_info(void)
{

	printf("Model: %s\n", "Siklu TBD");

	return checkboard();
}
#endif //

static int rescue_restore_boot_image(void);

static int is_image_valid(ulong load_addr) {
	const image_header_t *hdr = (image_header_t *) load_addr;
	// printf("%s() check image on address 0x%lx\n", __func__, load_addr);
	return image_check_magic(hdr) && //
			image_check_hcrc(hdr) && //
			image_check_dcrc(hdr);
}

/*
 *  copy image from ubi partition to RAM
 *  validate SW image
 */
static int validate_sw_image_and_copy2ram(int img2load) {
	int rc = 0;
	char buf[512];

	//
	//
	sprintf(buf, "mtdparts default");
	rc = _run_command(buf, 0);
	if (rc != 0) {
		printf(" Execute command \"%s\" FAIL\n", buf);
		return -1;
	}
#ifdef SW_PARTS_IS_PURE_NAND_PARTITIONS

	sprintf(buf, "nand read 0x%x uimage%d 0x%x",
			ADDR_IN_RAM4ACTIVE_UIMAGE, img2load, MAX_ACTIVE_UIMAGE_SIZE - 1);
	rc = _run_command(buf, 0);
	if (rc != 0) {
		printf(" Execute command \"%s\" FAIL\n", buf);
		return -1;
	}
#else
	//
	sprintf(buf, "ubi part uimage%d", img2load);
	rc = _run_command(buf, 0);
	if (rc != 0) {
		printf(" Execute command \"%s\" FAIL\n", buf);
		return -1;
	}
	//
	sprintf(buf, "ubi read 0x%x vol_uimage%d 0x%x", ADDR_IN_RAM4ACTIVE_UIMAGE,
			img2load, MAX_ACTIVE_UIMAGE_SIZE);
	rc = _run_command(buf, 0);
	if (rc != 0) {
		printf(" Execute command \"%s\" FAIL\n", buf);
		return -1;
	}
#endif // 	SW_PARTS_IS_PURE_NAND_PARTITIONS

	//
	sprintf(buf, "iminfo %x", ADDR_IN_RAM4ACTIVE_UIMAGE);
	rc = _run_command(buf, 0);
	if (rc != 0) {
		printf(" Execute command \"%s\" FAIL\n", buf);
		return -1;
	}

	return rc;
}
/*
 *   siklu_remarkM24
 */
static int modify_sikly_info_in_dtb_before_run_linux(uint dtb_addr_in_mem) {
	int rc = 0;
#if 0 // edikk TBD

	struct fdt_header *working_fdt = (struct fdt_header *) dtb_addr_in_mem;
	int node = fdt_path_offset(working_fdt, "/siklu-board-id");
	char temp[50];
	uchar enetaddr[6];
	int i, r;
	const char *p;
	extern int seeprom_get_mac_v1(__u8* mac_addr);

	if (node < 0)
	{
		printf("Could not modify siklu-board-id section in fdt: %s\n", fdt_strerror(node));
		return -1;
	}
	// Set assembly type.  siklu_remarkM25 relay type via device tree
	seeprom_get_assembly_type_v1(temp);
	rc = fdt_setprop_string(working_fdt, node, "board-assembly-type", temp);
	if (rc < 0)
	{
		printf("WARNING: could not set %s %s.\n", "board-assembly-type", fdt_strerror(rc));
		return -1;
	}
	// Set host-mac-addr
	seeprom_get_mac_v1(enetaddr);
	r = fdt_setprop_inplace(working_fdt, node, "host-mac-addr", enetaddr, 6);
	if (r != 0)
	{
		printf("%s() call fdt_setprop_inplace() error. line %d\n", __func__, __LINE__);
		return -1;
	}

	// Remove non existent ports
	{
		for (i = 0; i < 3; i++) // MV_SIKLU_WIGIG_BOARD we have up to 3 Ethernet ports
		{
			sprintf(temp, "eth%x", i);
			p = fdt_get_alias(working_fdt, temp);
			if (p)
			{
				SIKLU_NETWORK_PORT_TYPE_E eth_type = siklu_get_network_port_type(i);
				if (eth_type == SIKLU_NETWORK_PORT_TYPE_NONE)
				{
					printf("Port ETH%d should be removed from Device Tree\n", i);
					printf("Path: %s\n", p);
					fdt_del_node_and_alias(working_fdt, temp);
					/*
					 int nodeoff = -1;
					 node = fdt_path_offset(working_fdt, p);
					 fdt_del_node(working_fdt, nodeoff);
					 */
				}
				else
				{
					printf("Port ETH%d exists. do not remove it from Device Tree\n", i);
					printf("Path: %s\n", p);
				}
			}
		}
	}

	// setup MAC addresses
	for (i = 0; i < 3; i++)// MV_SIKLU_WIGIG_BOARD we have up to 3 Ethernet ports
	{
		sprintf(temp, "eth%x", i);
		p = fdt_get_alias(working_fdt, temp);
		if (p)
		{
			char temp2[50];
			node = fdt_path_offset(working_fdt, p);
			if (node <= 0)
			{
				debugp("%s() line %d, node %d\n", __func__, __LINE__, node);
				continue;
			}

			sprintf(temp2, (i ? "eth%daddr" : "ethaddr"), i);

			rc = eth_getenv_enetaddr(temp2, enetaddr);
			debugp("%s() line %d, enetaddr %x:%x:%x:%x:%x:%x, rc %d\n" ,
					__func__, __LINE__, enetaddr[0], enetaddr[1],enetaddr[2],
					enetaddr[3], enetaddr[4],enetaddr[5], rc);
			if (rc)
			{

				r = fdt_setprop_inplace(working_fdt, node, "mac-address", enetaddr, 6);
				if (r != 0)
				{
					printf("%s() call fdt_setprop_inplace() error. line %d\n", __func__, __LINE__);
					return -1;
				} //

			}
			else
			{
				printf("%s() call eth_getenv_enetaddr() error. line %d\n", __func__, __LINE__);
				return -1;
			}
		}
	}
#endif // 0
	return rc;
}

/*
 *
 */
static int unpack_uimage(uint uimage_ram_addr) {
	int rc = 0;
	char buf[256];

	//############################# extract kernel to RAM locations
	sprintf(buf, "imx %x 2 " KERNEL_ADDR_STR, uimage_ram_addr);
	rc = _run_command(buf, 0);
	if (rc != 0) {
		printf(" Kernel: Execute command \"%s\" FAIL\n", buf);
		return -1;
	}
	// ############################# extract RAMD
	// ROOTFS is SQUASHFS compressed image, no need to decompress it
	// simply extract and copy it to dest address
	int part = 1;// This is root file system part number inside a siklu uimage!!!!
	ulong data = 0;	// root file system offset relative to start of image
	ulong len = 0;	// root file system  size
	image_header_t *hdr = (image_header_t *) uimage_ram_addr;	//addr;
	image_multi_getimg(hdr, part, &data, &len);
	if ((data == 0) || (len == 0)) {
		printf(" Get ROOTFS param FAIL\n");
		return -1;
	}
	uint32_t ramd_hex_addr = ramd_addr;
	SKL_BOARD_TYPE_E board_type = siklu_get_board_type();
	debugp(" Copy ROOTFS from %x to %x, size %x\n", (uint32_t)data, (uint32_t)ramd_hex_addr, (uint32_t)len);
	memcpy((char*) ramd_hex_addr, (char*) data, len + 100);

	// ############################# extract DEvice tree DTB file
	// uimage is composed from 6 files: 1.rootfs 2.kernel 3.dtb file 4.uboot 5.mamangment convert script 6.8012 dtb file
	if ((board_type == SKL_BOARD_TYPE_PCB295) || (board_type == SKL_BOARD_TYPE_PCB295_AES))
		sprintf(buf, "imx %x 6 " DTB_ADDR_STR, uimage_ram_addr);// same as DTB_ADDR_HEX;
	else
		sprintf(buf, "imx %x 3 " DTB_ADDR_STR, uimage_ram_addr);// same as DTB_ADDR_HEX;
	rc = _run_command(buf, 0);
	if (rc != 0) {
		printf(" DTB: Execute command \"%s\" FAIL\n", buf);
		return -1;
	}

	// Modify fields in "siklu-board-id"   section  siklu_remarkM24
	rc = modify_sikly_info_in_dtb_before_run_linux(DTB_ADDR_HEX);
	// remove non existant network ports! siklu_remarkM21

	if (0)	// for debug only: display dtb after fixup process, remove after
	{
		sprintf(buf, "fdt addr %x", DTB_ADDR_HEX);
		_run_command(buf, 0);
		_run_command("fdt print", 0);
	}

	return rc;
}
extern int seeprom_get_assembly_type_v1(char* assembly);
/*
 * The function doesn't return!
 */
static int run_linux_code(int is_system_in_bist) {
	int rc = 0;
	char buf[600]; // holds linux command line
	int i = 0;
	const char* mtd_str = env_get("user_mtdparts");
	const char* nand_ecc = env_get("nandEcc");
	const char* ubifs_default_version = env_get("ubifs_default_version");
	const char* skl_additional_kernel_cmd = env_get("extra_cmd"); // //   siklu_remarkM41  siklu additional kernel commands

	if ( ! mtd_str) {
		/*
		 * WARNING: Change similar code in mx6ullevk.c
		 * board_mtdparts_default().
		 */
		SKL_BOARD_TYPE_E board_type = siklu_get_board_type();
		switch (board_type) {
			case SKL_BOARD_TYPE_PCB195:
			case SKL_BOARD_TYPE_PCB213:
			case SKL_BOARD_TYPE_PCB217:
			case SKL_BOARD_TYPE_PCB295:
			case SKL_BOARD_TYPE_PCB295_AES:
				mtd_str = MTDPARTS_DEFAULT_PCB217;
				break;
			case SKL_BOARD_TYPE_PCB277:
				mtd_str = MTDPARTS_DEFAULT_PCB277;
				break;
			default:
				printf("Error: Unknown board type 0x%x. Using PCB_217\n",
					board_type);
				mtd_str = MTDPARTS_DEFAULT_PCB217;
				break;
		}
	}
	if ( ! nand_ecc) {
		nand_ecc = "nfcConfig=4bitecc";
	}
	if ( ! ubifs_default_version)
		ubifs_default_version = UBIFS_DEFAULT_VERSION;

	i += sprintf(buf + i, 
		"env set bootargs console=ttymxc0,115200 %s %s initrd=0x%x,0x%x "
			"rootfstype=squashfs root=/dev/ram r ubifs.default_version=%s ",
				nand_ecc, mtd_str, RAMD_ADDR, RAMD_MAX_SIZE,
					ubifs_default_version);

	if (is_system_in_bist) { // add string to command line says about BIST mode
		const char *bist_state = env_get(SIKLU_BIST_ENVIRONMENT_NAME);
		i += sprintf(buf + i, "bist=%s ", bist_state);
	}

#ifndef  CONFIG_SIKLU_BOARD
	i += sprintf(buf + i, "board=evk ");
#else
	i += sprintf(buf + i, "board=siklu ");
#endif //     CONFIG_SIKLU_BOARD

/*
#ifdef SW_PARTS_IS_PURE_NAND_PARTITIONS
	i += sprintf(buf + i, "sw_image=nand ");
#else
	i += sprintf(buf + i, "sw_image=ubi ");
#endif //     SW_PARTS_IS_PURE_NAND_PARTITIONS
*/

	if (siklu_is_restore2fact_default()) {
		i += sprintf(buf + i, "rfd=on "); // mean ResetFactoryDefault=ON
	}

	// i += sprintf(buf + i, "ver=%s.%s.%srevv ", SIKLU_U_BOOT_VERSION, U_BOOT_SVNVERSION_STR, U_BOOT_DATE);
#ifdef SIKLU_GIT_VERSION_FORMAT
	i += sprintf(buf + i, "ver=%s.%s.%s-%srevv ", _VER_MAJOR, _VER_MINOR,
			_VER_BUILD, U_BOOT_SVNVERSION_STR);
#else
	i += sprintf(buf + i, "ver=%s.%d.%d.%s %srevv ", _VER_MAJOR, _VER_MINOR,
			_VER_BUILD, U_BOOT_SVNVERSION_STR, U_BOOT_DATE);
#endif

	i += sprintf(buf + i, "%s ", siklu_rtc_boot_arg());

	//
	if (skl_additional_kernel_cmd) //   siklu_remarkM41
	{
		printf(" Add Siklu additional commands to kernel command line\n");
		i += sprintf(buf + i, "%s ", skl_additional_kernel_cmd);
	}

	// run the command line for preset boot environment
	rc = _run_command(buf, 0);
	if (rc != 0) {
		printf(" Execute command \"%s\" FAIL\n", buf);
		return -1;
	}

	// return 0; // debug only -> open for prevent jump to linux!!!

	/* add here run command  bootz ${kernel_addr_r} - ${fdt_addr_r}  skip to linux here, no return! */
	i = 0;
	i += sprintf(buf + i, "bootz 0x%x - 0x%x", KERNEL_ADDR_HEX, DTB_ADDR_HEX);
	rc = _run_command(buf, 0);
	if (rc != 0) {
		printf(" Execute command \"%s\" FAIL\n", buf);
		return -1;
	}

	return rc;
}

/*
 *
 *
 */
static int execute_siklu_boot(int forced_image) {
	int rc = 0;
	int img2load = 0; // set by default
	const char *bist_state = env_get(SIKLU_BIST_ENVIRONMENT_NAME); //
	int is_system_in_bist;

	if (bist_state)
		is_system_in_bist = 1;
	else
		is_system_in_bist = 0;

	if (forced_image != BOOT_FROM_IMAGE_IN_ENV)
		img2load = forced_image;
	else {
		const char *primary_image_s = env_get("SK_primary_image");
		if (primary_image_s) {
			img2load = !!simple_strtoul(primary_image_s, NULL, 10);
		}
	}
	rc = validate_sw_image_and_copy2ram(img2load); // validate preferred bank

	if (rc < 0) // validating fail, attempt to load next uimage
			{
		img2load = !img2load;
		rc = validate_sw_image_and_copy2ram(img2load); // validate mate image
		if (rc < 0) { // both images are wrong!
			printf("%s()  Both uimage files are wrong\n", __func__);
			rc = rescue_restore_boot_image();
			if (rc >= 0) {
				siklu_wait_user4prevent_card_reboot();
				return 0; //
			}
		} else {
			// here we need change boot selector to opposite side
			char new_part[20];
			sprintf(new_part, "%d", img2load);
			env_set("SK_primary_image", new_part);
			env_save();
			printf(
					"\n\n\tSwap boot partition due to bad current. The system will up after reboot\n\n");
			udelay(1000);
			_run_command("reset", 0);

		}
	}

	printf("\nTrying %s uimage... \n", (img2load == 0) ? ("1st") : ("2nd"));

	rc = unpack_uimage(ADDR_IN_RAM4ACTIVE_UIMAGE);
	if (rc != 0) {
		printf(" ERROR, exit\n");
		return -1;
	}

	rc = run_linux_code(is_system_in_bist); // the function doesn't return, jump to linux here!
	if (rc != 0) {
		printf(" ERROR, exit\n");
		return -1;
	}

	return rc;
}

static int execute_siklu_boot_from_ram(ulong img_addr) {
	int rc = 0;

	const char *bist_state = env_get(SIKLU_BIST_ENVIRONMENT_NAME);   //
	int is_system_in_bist;
	// char buf[512];

	if (bist_state)
		is_system_in_bist = 1;
	else
		is_system_in_bist = 0;

	printf("\nTrying load uimage from address 0x%x... \n", (uint) img_addr);

	rc = unpack_uimage(img_addr);
	if (rc != 0) {
		printf("Unpack ERROR, exit\n");
		return -1;
	}

	rc = run_linux_code(is_system_in_bist); // the function doesn't return, jump to linux here!
	if (rc != 0) {
		printf(" ERROR, exit\n");
		return -1;
	}

	return rc;
}
/*
 * ask for uimage file from default TFTP server,
 * program it in first uimage partition
 * preset SK_primary image environment
 * reboot
 *
 */
static int rescue_restore_boot_image(void) {
	static int rc = 0;
	char buf[200];
	ulong faddr = 0;
	ulong fsize = 0;
	char *s;

	printf("%s()  Execute RESQUE RESTORE and REBOOT\n", __func__);
	// execute 'dhcp' command, get network parameters, get uimage file name, server IP
	// sprintf(buf, "setenv autoload no;dhcp");
	sprintf(buf, "dhcp"); // current command gets pointer to CVMX uImage instead NXP!
	rc = _run_command(buf, 0);
	if (rc != 0) {
		printf("Execution command \"%s\" FAIL.\n", buf);
		return -1;
	}

	sprintf(buf, "tftp");
	rc = _run_command(buf, 0);
	if (rc != 0) {
		printf("Execution command \"%s\" FAIL.\n", buf);
		return -1;
	}

	// check file size and load address
	if ((s = env_get("fileaddr")) == NULL) {
		printf("File address isn't set\n");
		return -1;
	}
	faddr = simple_strtoul(s, NULL, 16);
	if ((s = env_get("filesize")) == NULL) {
		printf("File size isn't defined\n");
		return -1;
	}
	fsize = simple_strtoul(s, NULL, 16);

	// check that received over tftp image is valid
	if (!is_image_valid(faddr)) {
		printf("Received image is wrong\n");
		return -1;
	}

	// prepare NAND flash, execute commands:
	//      nand  erase.chip;mtdpart default
	//      ubi part uimage0;ubi create vol_uimage0;ubi part uimage1;ubi create vol_uimage1
	sprintf(buf, "nand  erase.chip;mtdpart default");
	rc = _run_command(buf, 0);
	if (rc != 0) {
		printf("Execution command \"%s\" FAIL.\n", buf);
		return -1;
	}
	sprintf(buf, "ubi part uimage1;ubi create vol_uimage1"); // start create from vol_uimage1
	rc = _run_command(buf, 0);
	if (rc != 0) {
		printf("Execution command \"%s\" FAIL.\n", buf);
		return -1;
	}
	sprintf(buf, "ubi part uimage0;ubi create vol_uimage0"); // after this create vol_uimage0
	rc = _run_command(buf, 0);
	if (rc != 0) {
		printf("Execution command \"%s\" FAIL.\n", buf);
		return -1;
	}

	// program image to uimage0 mtd partition
	//      Execute command: ubi write 0x1000000  vol_uimage0    ${filesize}
	sprintf(buf, "ubi write 0x%lx  vol_uimage0   0x%lx", faddr, fsize);
	rc = _run_command(buf, 0);
	if (rc != 0) {
		printf("Execution command \"%s\" FAIL.\n", buf);
		return -1;
	}

	// save default regular environment
	sprintf(buf, "env save");
	rc = _run_command(buf, 0);
	if (rc != 0) {
		printf("Execution command \"%s\" FAIL.\n", buf);
		return -1;
	}

	return 0;
}

/*
 *
 *
 *
 *
 *
 */
static int do_siklu_boot(cmd_tbl_t * cmdtp, int flag, int argc,
		char * const argv[]) {
	int rc = -1;

	(void) cmdtp;
	(void) flag;
	(void) argc;
	(void) argv;

	if (env_get("SK_primary_image") == 0) {
		printf(
				"No SK_primary_image environment!... The SW should be restored\n");
		rc = rescue_restore_boot_image();
		if (rc >= 0) {
			siklu_wait_user4prevent_card_reboot();
		}
	}

	switch (argc) {
	case 2:  // command called with 1 parameter
	{
		int img = simple_strtoul(argv[1], NULL, 10);
		if ((img >= 0) && (img <= 1))
			rc = execute_siklu_boot(img);
	}
		break;
	default:
		execute_siklu_boot(BOOT_FROM_IMAGE_IN_ENV);
		break;
	}

	return rc;
}

/*
 *
 *
 */
static int do_siklu_ram_boot(cmd_tbl_t * cmdtp, int flag, int argc,
		char * const argv[]) {
	int rc = -1;

	ulong img_addr = 0;

	if (argc != 2) {
		printf(" Called with wrong args num %d\n", argc);
		return 0;
	}

	img_addr = simple_strtoul(argv[1], NULL, 16);
	rc = execute_siklu_boot_from_ram(img_addr);

	return rc;
}


U_BOOT_CMD(siklu_boot, 5, 0, do_siklu_boot,
		"Boot Siklu software from FLASH storage", "[img2load* none/0/1] ");
U_BOOT_CMD(siklu_boot_ram, 5, 0, do_siklu_ram_boot,
		"Boot Siklu software from RAM", "[uimage addr] ");

#endif
