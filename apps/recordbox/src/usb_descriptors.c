/*
 * USB descriptors for the RecordBox ADB transport.
 * Matches the stock Mini3 identity (VID 0483 / PID 0ADB) and serial number
 * so the existing Windows ADB driver binding keeps working.
 */
#include "usbd_core.h"
#include "usbd_adb.h"
#include "sys/chip_id.h"

#include <string.h>

#define ADB_IN_EP  0x83
#define ADB_OUT_EP 0x02

#ifdef CONFIG_USB_HS
#define ADB_EP_MPS 512
#else
#define ADB_EP_MPS 64
#endif

#define USB_VID 0x0483
#define USB_PID 0x0ADB
#define USB_BCD_DEVICE 0x0107

#define ADB_DESC_LEN 23
#define USB_CONFIG_SIZE_ADB (9 + ADB_DESC_LEN)

enum {
    ITF_ADB = 0,
    ITF_ADB_TOTAL,
};

static const uint8_t device_descriptor[] = {
    USB_DEVICE_DESCRIPTOR_INIT(USB_2_0,
                               0x00, 0x00, 0x00,
                               USB_VID, USB_PID,
                               USB_BCD_DEVICE,
                               0x01)
};

static const uint8_t config_descriptor[] = {
    USB_CONFIG_DESCRIPTOR_INIT(USB_CONFIG_SIZE_ADB,
                               ITF_ADB_TOTAL,
                               0x01,
                               USB_CONFIG_BUS_POWERED | USB_CONFIG_REMOTE_WAKEUP,
                               100),
    USB_INTERFACE_DESCRIPTOR_INIT(ITF_ADB, 0x00, 0x02, 0xFF, 0x42, 0x01, 0x04),
    USB_ENDPOINT_DESCRIPTOR_INIT(ADB_OUT_EP, 0x02, ADB_EP_MPS, 0x00),
    USB_ENDPOINT_DESCRIPTOR_INIT(ADB_IN_EP, 0x02, ADB_EP_MPS, 0x00),
};

static const uint8_t device_quality_descriptor[] = {
    USB_DEVICE_QUALIFIER_DESCRIPTOR_INIT(USB_2_0, 0x00, 0x00, 0x00, 0x01),
};

static char usb_serial[17];

static const char *string_descriptors[] = {
    (const char[]){ 0x09, 0x04 },
    "ListenAI",
    CONFIG_BOARD_NAME,
    usb_serial,
    "ADB Interface",
};

static const uint8_t *device_descriptor_callback(uint8_t speed)
{
    (void)speed;
    return device_descriptor;
}

static const uint8_t *config_descriptor_callback(uint8_t speed)
{
    (void)speed;
    return config_descriptor;
}

static const uint8_t *device_quality_descriptor_callback(uint8_t speed)
{
    (void)speed;
    return device_quality_descriptor;
}

static const char *string_descriptor_callback(uint8_t speed, uint8_t index)
{
    (void)speed;

    if (index >= (sizeof(string_descriptors) / sizeof(string_descriptors[0]))) {
        return NULL;
    }

    return string_descriptors[index];
}

const struct usb_descriptor recordbox_usb_descriptor = {
    .device_descriptor_callback = device_descriptor_callback,
    .config_descriptor_callback = config_descriptor_callback,
    .device_quality_descriptor_callback = device_quality_descriptor_callback,
    .string_descriptor_callback = string_descriptor_callback,
};

const uint8_t g_adb_in_ep = ADB_IN_EP;
const uint8_t g_adb_out_ep = ADB_OUT_EP;

void recordbox_usb_descriptors_prepare(void)
{
    if (usb_serial[0] == '\0') {
        memcpy(usb_serial, sys_chip_id_get(), sizeof(usb_serial));
    }
}
