/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * USB keyboard on the USB host, as an input device.
 *
 * Only the boot protocol is supported: the driver binds to a HID interface
 * of the boot keyboard subclass (0x03/0x01/0x01), switches it to the boot
 * protocol and reads its 8-byte input reports (modifiers, reserved byte and
 * up to six keys) from the interrupt IN endpoint. Each change is reported
 * as INPUT_EV_KEY events with the INPUT_KEY_* code of the HID usage. The
 * LEDs (output reports) and the report protocol are not supported.
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/input/input.h>
#include <zephyr/input/input_hid.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/usb/class/hid.h>
#include <zephyr/logging/log.h>

#include "usbh_ch9.h"
#include "usbh_class.h"
#include "usbh_desc.h"
#include "usbh_device.h"

LOG_MODULE_REGISTER(usbh_hid_kbd, CONFIG_USBH_HID_KBD_LOG_LEVEL);

#define DT_DRV_COMPAT zephyr_usbh_hid_kbd

/* HID 1.11, 7.2: class requests to the interface */
#define USBH_HID_KBD_REQTYPE                                                                       \
	((USB_REQTYPE_TYPE_CLASS << 5) | USB_REQTYPE_RECIPIENT_INTERFACE)
#define USBH_HID_KBD_PROTOCOL_BOOT 0U

/* HID 1.11, B.1: modifiers, reserved, six key usages */
#define USBH_HID_KBD_REPORT_LEN 8U
#define USBH_HID_KBD_KEYS       6U
/* Usage reported in all key slots when too many keys are down */
#define USBH_HID_KBD_ROLLOVER   0x01U

/* Highest HID usage looked up, and the size of the table for it */
#define USBH_HID_KBD_USAGES 256U

struct usbh_hid_kbd_data {
	/* Protects all of the below */
	struct k_mutex lock;
	struct usb_device *udev;
	uint8_t ep;
	uint16_t mps;
	/* Pending IN transfer, NULL if none */
	struct uhc_transfer *xfer;
	/* Last report, to find the keys that changed */
	uint8_t report[USBH_HID_KBD_REPORT_LEN];
};

/* INPUT_KEY_* of each modifier bit, HID 1.11, 8.3 */
static const uint16_t usbh_hid_kbd_modifiers[8] = {
	INPUT_KEY_LEFTCTRL,  INPUT_KEY_LEFTSHIFT,  INPUT_KEY_LEFTALT,  INPUT_KEY_LEFTMETA,
	INPUT_KEY_RIGHTCTRL, INPUT_KEY_RIGHTSHIFT, INPUT_KEY_RIGHTALT, INPUT_KEY_RIGHTMETA,
};

/* INPUT_KEY_* of each keyboard usage, 0 if none: the inverse of input_to_hid_code() */
static uint16_t usbh_hid_kbd_codes[USBH_HID_KBD_USAGES];

static int usbh_hid_kbd_submit(const struct device *dev);

static bool usbh_hid_kbd_has(const uint8_t *const keys, const uint8_t usage)
{
	for (size_t i = 0; i < USBH_HID_KBD_KEYS; i++) {
		if (keys[i] == usage) {
			return true;
		}
	}

	return false;
}

static void usbh_hid_kbd_key(const struct device *dev, const uint8_t usage, const bool pressed)
{
	uint16_t code = usbh_hid_kbd_codes[usage];

	if (code == 0U) {
		LOG_DBG("No key code for usage 0x%02x", usage);
		return;
	}

	(void)input_report_key(dev, code, pressed ? 1 : 0, true, K_FOREVER);
}

/* Report the keys that changed from the last report to this one, lock held */
static void usbh_hid_kbd_process(const struct device *dev, const uint8_t *const report)
{
	struct usbh_hid_kbd_data *const data = dev->data;
	const uint8_t *const old_keys = &data->report[2];
	const uint8_t *const new_keys = &report[2];
	uint8_t changed = data->report[0] ^ report[0];

	if (new_keys[0] == USBH_HID_KBD_ROLLOVER) {
		return;
	}

	for (size_t i = 0; i < ARRAY_SIZE(usbh_hid_kbd_modifiers); i++) {
		if ((changed & BIT(i)) != 0U) {
			(void)input_report_key(dev, usbh_hid_kbd_modifiers[i],
					       (report[0] & BIT(i)) != 0U ? 1 : 0, true,
					       K_FOREVER);
		}
	}

	for (size_t i = 0; i < USBH_HID_KBD_KEYS; i++) {
		if (old_keys[i] != 0U && !usbh_hid_kbd_has(new_keys, old_keys[i])) {
			usbh_hid_kbd_key(dev, old_keys[i], false);
		}
	}

	for (size_t i = 0; i < USBH_HID_KBD_KEYS; i++) {
		if (new_keys[i] != 0U && !usbh_hid_kbd_has(old_keys, new_keys[i])) {
			usbh_hid_kbd_key(dev, new_keys[i], true);
		}
	}

	memcpy(data->report, report, sizeof(data->report));
}

/* Release the keys still down, as if an empty report had come; lock held */
static void usbh_hid_kbd_release_all(const struct device *dev)
{
	static const uint8_t empty[USBH_HID_KBD_REPORT_LEN];

	usbh_hid_kbd_process(dev, empty);
}

static int usbh_hid_kbd_cb(struct usb_device *const udev, struct uhc_transfer *const xfer)
{
	const struct device *dev = xfer->priv;
	struct usbh_hid_kbd_data *const data = dev->data;
	struct net_buf *const buf = xfer->buf;
	int err = xfer->err;

	ARG_UNUSED(udev);

	k_mutex_lock(&data->lock, K_FOREVER);

	if (err == 0 && data->udev != NULL && buf != NULL &&
	    buf->len >= USBH_HID_KBD_REPORT_LEN) {
		usbh_hid_kbd_process(dev, buf->data);
	} else if (err == 0) {
		LOG_DBG("Short report of %u bytes", buf != NULL ? buf->len : 0U);
	} else if (err != -ECONNRESET) {
		LOG_ERR("Report transfer failed (%d)", err);
	}

	data->xfer = NULL;

	k_mutex_unlock(&data->lock);

	if (buf != NULL) {
		net_buf_unref(buf);
	}
	(void)uhc_xfer_unref(xfer);

	/* Keep reading unless the keyboard is gone or broken */
	if (err == 0 && usbh_hid_kbd_submit(dev) != 0) {
		LOG_ERR("Failed to read the next report");
	}

	return 0;
}

static int usbh_hid_kbd_submit(const struct device *dev)
{
	struct usbh_hid_kbd_data *const data = dev->data;
	struct uhc_transfer *xfer;
	struct net_buf *buf;
	int ret = 0;

	k_mutex_lock(&data->lock, K_FOREVER);

	if (data->udev == NULL || data->xfer != NULL) {
		goto unlock;
	}

	buf = usbh_xfer_buf_alloc(data->udev, data->mps);
	if (buf == NULL) {
		ret = -ENOMEM;
		goto unlock;
	}

	xfer = usbh_xfer_alloc(data->udev, data->ep, usbh_hid_kbd_cb, (void *)dev);
	if (xfer == NULL) {
		net_buf_unref(buf);
		ret = -ENOMEM;
		goto unlock;
	}

	ret = usbh_xfer_buf_add(data->udev, xfer, buf);
	if (ret == 0) {
		ret = usbh_xfer_enqueue(data->udev, xfer);
	}

	if (ret != 0) {
		net_buf_unref(buf);
		(void)uhc_xfer_unref(xfer);
		goto unlock;
	}

	data->xfer = xfer;

unlock:
	k_mutex_unlock(&data->lock);

	return ret;
}

static int usbh_hid_kbd_class_init(struct usbh_class_data *const c_data)
{
	ARG_UNUSED(c_data);

	return 0;
}

static int usbh_hid_kbd_class_probe(struct usbh_class_data *const c_data,
				    struct usb_device *const udev, const uint8_t iface)
{
	const struct device *dev = c_data->priv;
	struct usbh_hid_kbd_data *const data = dev->data;
	const uint8_t ifnum = (iface == USBH_CLASS_IFNUM_DEVICE) ? 0U : iface;
	const struct usb_if_descriptor *if_desc;
	const struct usb_desc_header *desc;
	const struct usb_ep_descriptor *in_desc = NULL;
	int ret;

	if_desc = usbh_desc_get_iface(udev, ifnum);
	if (if_desc == NULL || if_desc->bInterfaceClass != USB_BCC_HID ||
	    if_desc->bInterfaceSubClass != 0x01U ||
	    if_desc->bInterfaceProtocol != HID_BOOT_IFACE_CODE_KEYBOARD) {
		return -ENOTSUP;
	}

	for (desc = usbh_desc_get_next(if_desc);
	     desc != NULL && desc->bDescriptorType != USB_DESC_INTERFACE;
	     desc = usbh_desc_get_next(desc)) {
		const struct usb_ep_descriptor *const ep_desc = (const void *)desc;

		if (usbh_desc_is_valid_endpoint(desc) &&
		    (ep_desc->bmAttributes & USB_EP_TRANSFER_TYPE_MASK) == USB_EP_TYPE_INTERRUPT &&
		    USB_EP_DIR_IS_IN(ep_desc->bEndpointAddress)) {
			in_desc = ep_desc;
			break;
		}
	}

	if (in_desc == NULL) {
		LOG_ERR("Interface %u has no interrupt IN endpoint", ifnum);
		return -ENOTSUP;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = (data->udev != NULL) ? -EBUSY : 0;
	k_mutex_unlock(&data->lock);
	if (ret != 0) {
		return ret;
	}

	/* The boot report layout, whatever the report descriptor says */
	ret = usbh_req_setup(udev, USBH_HID_KBD_REQTYPE, USB_HID_SET_PROTOCOL,
			     USBH_HID_KBD_PROTOCOL_BOOT, ifnum, 0U, NULL);
	if (ret != 0) {
		LOG_ERR("Set Protocol failed (%d)", ret);
		return ret;
	}

	/* Reports on changes only; a keyboard may stall this, which is fine */
	ret = usbh_req_setup(udev, USBH_HID_KBD_REQTYPE, USB_HID_SET_IDLE, 0U, ifnum, 0U, NULL);
	if (ret != 0) {
		LOG_DBG("Set Idle failed (%d)", ret);
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	data->udev = udev;
	data->ep = in_desc->bEndpointAddress;
	data->mps = USB_MPS_EP_SIZE(sys_le16_to_cpu(in_desc->wMaxPacketSize));
	memset(data->report, 0, sizeof(data->report));
	k_mutex_unlock(&data->lock);

	LOG_INF("Keyboard %04x:%04x, interface %u, endpoint 0x%02x",
		udev->dev_desc.idVendor, udev->dev_desc.idProduct, ifnum, data->ep);

	ret = usbh_hid_kbd_submit(dev);
	if (ret != 0) {
		LOG_ERR("Failed to read reports (%d)", ret);
	}

	return 0;
}

static int usbh_hid_kbd_class_removed(struct usbh_class_data *const c_data)
{
	const struct device *dev = c_data->priv;
	struct usbh_hid_kbd_data *const data = dev->data;

	/* The host controller returns the pending transfer with -ECONNRESET */
	k_mutex_lock(&data->lock, K_FOREVER);
	data->udev = NULL;
	usbh_hid_kbd_release_all(dev);
	k_mutex_unlock(&data->lock);

	LOG_INF("Keyboard removed");

	return 0;
}

static struct usbh_class_api usbh_hid_kbd_class_api = {
	.init = usbh_hid_kbd_class_init,
	.probe = usbh_hid_kbd_class_probe,
	.removed = usbh_hid_kbd_class_removed,
};

static const struct usbh_class_filter usbh_hid_kbd_filters[] = {
	{
		.flags = USBH_CLASS_MATCH_CODE_TRIPLE,
		.class = USB_BCC_HID,
		.sub = 0x01,
		.proto = HID_BOOT_IFACE_CODE_KEYBOARD,
	},
	{0},
};

static int usbh_hid_kbd_init(const struct device *dev)
{
	struct usbh_hid_kbd_data *const data = dev->data;

	static bool mapped;

	k_mutex_init(&data->lock);

	if (!mapped) {
		for (uint16_t code = 1U; code < USBH_HID_KBD_USAGES; code++) {
			int16_t usage = input_to_hid_code(code);

			if (usage > 0 && usage < (int16_t)USBH_HID_KBD_USAGES &&
			    usbh_hid_kbd_codes[usage] == 0U) {
				usbh_hid_kbd_codes[usage] = code;
			}
		}
		mapped = true;
	}

	return 0;
}

#define USBH_HID_KBD_DEFINE(n)                                                                     \
	static struct usbh_hid_kbd_data usbh_hid_kbd_data_##n;                                     \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, usbh_hid_kbd_init, NULL, &usbh_hid_kbd_data_##n, NULL,            \
			      POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, NULL);              \
                                                                                                   \
	USBH_DEFINE_CLASS(usbh_hid_kbd_c_data_##n, &usbh_hid_kbd_class_api,                        \
			  (void *)DEVICE_DT_INST_GET(n), usbh_hid_kbd_filters)

DT_INST_FOREACH_STATUS_OKAY(USBH_HID_KBD_DEFINE);
