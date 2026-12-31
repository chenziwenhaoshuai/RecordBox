/*
 * Minimal CherryUSB ADB device bring-up for RecordBox.
 * Provides `adb shell` (logs + debug commands) on the board's USB-C port.
 */
#include "soc/chip.h"
#include "lisa_log.h"

#include "usbd_core.h"
#include "adb.h"
#include "adb_device.h"
#include "adb_reboot.h"
#include "adb_shell.h"

#include "FreeRTOS.h"
#include "task.h"

#define TAG "app_usb"

extern const struct usb_descriptor recordbox_usb_descriptor;
extern const uint8_t g_adb_in_ep;
extern const uint8_t g_adb_out_ep;
extern void recordbox_usb_descriptors_prepare(void);

static uint8_t g_usb_busid;
static struct usbd_interface adb_intf;

static void usbd_event_handler(uint8_t busid, uint8_t event)
{
    (void)busid;

    switch (event) {
    case USBD_EVENT_RESET:
        LOGI("USB reset");
        break;
    case USBD_EVENT_CONNECTED:
        LOGI("USB connected");
        break;
    case USBD_EVENT_DISCONNECTED:
        LOGI("USB disconnected");
        break;
    case USBD_EVENT_CONFIGURED:
        LOGI("USB configured");
        break;
    default:
        break;
    }
}

int recordbox_usb_start(void)
{
    IP_SYSCTRL->REG_PERI_CLK_CFG6.bit.ENA_USB_CLK = 0x01;
    IP_CMN_SYS->REG_USB_CTRL1.bit.USBPHY_OUTCLKSEL = 0x1;
    IP_CMN_SYS->REG_USB_CTRL1.bit.USBC_CFG_IDDIG = 0x1;
    IP_CMN_SYS->REG_USB_CTRL1.bit.UTMI_DATABUS16_8 = 0x1;

    recordbox_usb_descriptors_prepare();

    usbd_desc_register(g_usb_busid, &recordbox_usb_descriptor);
    usbd_add_interface(g_usb_busid,
                       adb_dev_init_intf(g_usb_busid, &adb_intf,
                                         g_adb_in_ep, g_adb_out_ep));

    adb_init();
#if CONFIG_ADB_REBOOT
    adb_reboot_init();
#endif
#if CONFIG_ADB_SHELL
    adb_shell_init();
#endif

    usbd_initialize(g_usb_busid, USBC_BASE, usbd_event_handler);
    LOGI("CherryUSB ADB initialized");
    return 0;
}

static void usb_start_task(void *arg)
{
    (void)arg;

    vTaskDelay(pdMS_TO_TICKS(300));
    recordbox_usb_start();

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

int recordbox_usb_start_async(void)
{
    BaseType_t ret = xTaskCreate(usb_start_task, "usb", 3072, NULL, 5, NULL);
    return ret == pdPASS ? 0 : -1;
}
