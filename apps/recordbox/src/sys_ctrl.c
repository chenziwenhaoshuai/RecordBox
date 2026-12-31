/*
 * System control helpers for RecordBox:
 *  - sys_platform_recovery(): enter the official boot recovery (ADB) so
 *    adb_download.ps1 / cskburn style workflows keep working.
 *  - `recovery` / `reboot` shell commands for adb shell.
 */
#include <stdint.h>
#include <stdio.h>

#include "chip.h"
#include "PowerManager.h"
#include "sys/reboot.h"

#include "shell.h"
#include "lisa_log.h"

#define TAG "sys_ctrl"

#define BOOT_INFO_REBOOT_CNT_MASK     0x000000FFu
#define BOOT_INFO_RECOVER_REASON_MASK 0x0000FF00u
#define BOOT_INFO_RECOVER_REASON_SOFT 0x00000100u
#define BOOT_INFO_HANDSHAKE_TIMEOUT   (1u << 29)
#define BOOT_INFO_WDT_FLAG            (1u << 30)
#define BOOT_INFO_RECOVERY_REQ        (1u << 31)
#define SYSTEM_SW_RESET_KEY           0xCAFE000Au

void power_reboot_recovery(void)
{
    uint32_t reset_cause = IP_AON_CTRL->REG_SYSRST_STATUS.all;
    IP_AON_CTRL->REG_SYSRST_STATUS.all = reset_cause;
    (void)IP_AON_CTRL->REG_SYSRST_STATUS.all;

    uint32_t boot_info = IP_AON_CTRL->REG_AON_DIG_RSVD4.all;
    boot_info &= ~(BOOT_INFO_REBOOT_CNT_MASK | BOOT_INFO_RECOVER_REASON_MASK |
                   BOOT_INFO_HANDSHAKE_TIMEOUT | BOOT_INFO_WDT_FLAG | BOOT_INFO_RECOVERY_REQ);
    boot_info |= BOOT_INFO_RECOVER_REASON_SOFT | BOOT_INFO_RECOVERY_REQ;
    IP_AON_CTRL->REG_AON_DIG_RSVD4.all = boot_info;
    (void)IP_AON_CTRL->REG_AON_DIG_RSVD4.all;
    __RWMB();

    IP_AON_IOMUX->REG_PAD_AON_GPIOB_03.all &= ~(0xFu << 21);
    IP_AON_IOMUX->REG_PAD_AON_GPIOB_03.all |= (0xEu << 21);
    (void)IP_AON_IOMUX->REG_PAD_AON_GPIOB_03.all;
    __RWMB();

    while (1) {
        IP_SYSCTRL->REG_SW_RESET_CP1.bit.CMNSW2CMN_RST_EN = 1;
        IP_SYSCTRL->REG_SW_RESET_CP1.bit.CMNSW2CP_RST_EN = 1;
        IP_SYSCTRL->REG_SW_RESET_CP1.bit.CMNSW2AP_RST_EN = 1;
        __RWMB();
        IP_SYSCTRL->REG_SW_RESET_CP0.all = SYSTEM_SW_RESET_KEY;
        __RWMB();
    }
}

void sys_platform_recovery(void)
{
    LOGI("rebooting into boot recovery");
    power_reboot_recovery();
}

static int cmd_recovery(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    power_reboot_recovery();
    return 0;
}

static int cmd_reboot(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    LOGI("rebooting");
    sys_arch_reboot(SYS_REBOOT_SOFT);
    while (1) {
        __asm__ volatile("wfi");
    }
    return 0;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0) | SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN) |
                     SHELL_CMD_DISABLE_RETURN,
                 recovery, cmd_recovery, enter boot recovery mode);

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0) | SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN) |
                     SHELL_CMD_DISABLE_RETURN,
                 reboot, cmd_reboot, reboot the chip);
