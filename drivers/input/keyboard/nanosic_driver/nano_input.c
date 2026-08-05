/** ***************************************************************************
 * @file nano_input.c
 *
 * @brief implent nanosic virtual input driver such as keyboard , mouse and touch
 *
 * <em>Copyright (C) 2010, Nanosic, Inc.  All rights reserved.</em>
 * Author : Bin.yuan bin.yuan@nanosic.com
 * */

/*
 * This software is licensed under the terms of the GNU General Public
 * License version 2, as published by the Free Software Foundation, and
 * may be copied, distributed, and modified under those terms.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 */

#include <linux/module.h>
#include <linux/input.h>
#include <linux/hid.h>
#include <linux/leds.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/workqueue.h>

#include "nano_macro.h"
#include "nano_input.h"

#define NANOSIC_BACKLIGHT	0x23
#define NANOSIC_CAPS_XM2022	0x26
#define NANOSIC_CAPS		0x2e

struct nanosic_input_devices {
	struct nano_input_create_dev keyboard_info;
	struct led_classdev backlight;
	struct delayed_work caps_retry;
	bool has_backlight;
	bool lights_active;
	bool caps_lock;
	u8 brightness;
	struct hid_device *consumer;
	struct hid_device *keyboard;
	struct hid_device *touch;
	struct hid_device *mouse;
};

static DEFINE_MUTEX(gInputDevicesLock);
static struct nanosic_input_devices __rcu *gInputDevices;
/* Physical attachment outlives the HID devices while the cover is folded. */
static u32 attachment_generation;
static bool attached;
static void *input_owner;

/* HID and LED workers must never wait on the lock held by unregister. */
static DEFINE_MUTEX(lights_lock);
static bool xm2022;

/*定义虚拟化的键盘,鼠标,触摸设备*/
static struct nano_input_create_dev gConsumerDevice =
{
    .name = "Xiaomi Consumer",
    .rd_data = HID_ConsumerReportDescriptor,
    .rd_size = sizeof(HID_ConsumerReportDescriptor),
    .vendor  = 0x15D9,
    .product = 0xA4,
    .bus     = BUS_VIRTUAL,
};

static struct nano_input_create_dev gKeyboardDevice =
{
    .name = "Xiaomi Keyboard",
    .rd_data = HID_KeyboardReportDescriptor,
    .rd_size = sizeof(HID_KeyboardReportDescriptor),
    .vendor  = 0x15D9,
    .product = 0xA3,
    .bus     = BUS_VIRTUAL,
};
/*鼠标通道*/
static struct nano_input_create_dev gMouseDevice =
{
    .name = "Xiaomi Mouse",
    .rd_data = HID_MouseReportDescriptor,
    .rd_size = sizeof(HID_MouseReportDescriptor),
    .vendor  = 0x15D9,
    .product = 0xA2,
    .bus     = BUS_VIRTUAL,
};
/*触摸通道*/
static struct nano_input_create_dev gTouchDevice =
{
    .name = "Xiaomi Touch",
    .rd_data = HID_TouchReportDescriptor,
    .rd_size = sizeof(HID_TouchReportDescriptor),
    .vendor  = 0x15D9,
    .product = 0xA1,
    .bus     = BUS_VIRTUAL,
};

/*
 * Android adjusts the light on the device that sent the key. Split report 6
 * so illumination goes to the keyboard and media keys stay on the consumer
 * device. Send both releases, including when moving directly between keys.
 */
static int nanosic_consumer_report(struct nanosic_input_devices *devices,
				   const u8 *buf, size_t len)
{
	/* Leave room for the HID parser's unaligned field reads. */
	u8 keys[2 + 7] = { 0x06 };
	u8 media[3 + 7] = { 0x06 };
	int ret;

	if (len < 3 || buf[0] != 0x06)
		return -EINVAL;

	switch (buf[1] | (buf[2] << 8)) {
	case 0x79:
		keys[1] = BIT(0);
		break;
	case 0x7a:
		keys[1] = BIT(1);
		break;
	case 0x35:
	case 0x7c:
		keys[1] = BIT(2);
		break;
	default:
		media[1] = buf[1];
		media[2] = buf[2];
		break;
	}

	ret = hid_input_report(devices->keyboard, HID_INPUT_REPORT, keys, 2, 0);
	return hid_input_report(devices->consumer, HID_INPUT_REPORT, media, 3, 0) ?: ret;
}

/** **************************************************************************
 * @brief Nanosic_input_write
 *        data inject to input layer , 键盘,鼠标,多指数据的注入
 ** */
int
Nanosic_input_write(EM_PacketType type ,void *buf, size_t len)
{
	struct nanosic_input_devices *devices;
	struct hid_device *hid = NULL;
	int ret = 0;

	if (!buf || !len)
		return -EINVAL;

	/*
	 * Reports can arrive from both workqueue and timer contexts.  Keep the
	 * published device set alive with RCU while allowing disabled reports to
	 * be dropped without taking a sleeping lock.
	 */
	rcu_read_lock();
	devices = rcu_dereference(gInputDevices);
	if (!devices)
		goto out;

	switch(type)
	{
		case EM_PACKET_KEYBOARD:
			hid = devices->keyboard;
			break;

		case EM_PACKET_CONSUMER:
			if (devices->has_backlight) {
				ret = nanosic_consumer_report(devices, buf, len);
				goto out;
			}
			hid = devices->consumer;
			break;

		case EM_PACKET_MOUSE:
			hid = devices->mouse;
			break;

		case EM_PACKET_TOUCH:
			hid = devices->touch;
			break;

		default:
			break;
	}

	if (hid) {
		ret = hid_input_report(hid, HID_INPUT_REPORT, buf,
				       min_t(size_t, len, 100), 0);
		if (ret)
			dbgprint(ERROR_LEVEL,
				 "Nanosic_input_write: report type %d err: %d\n",
				 type, ret);
	}

out:
	rcu_read_unlock();
	return ret;
}

static int nanosic_send_command(u8 protocol, u8 target, u8 cmd, u8 value)
{
	u8 frame[I2C_DATA_LENGTH_WRITE] = {
		0x32, 0x00, 0x4e, protocol, FIELD_HOST, target, cmd, 1, value,
	};
	int i, ret;

	if (!READ_ONCE(attached))
		return -ENODEV;

	for (i = 2; i < 9; i++)
		frame[9] += frame[i];

	ret = Nanosic_i2c_write(READ_ONCE(gI2c_client), frame, sizeof(frame));
	return ret < 0 ? ret : 0;
}

static int nanosic_set_caps(struct nanosic_input_devices *devices, bool retry)
{
	u8 cmd = xm2022 ? NANOSIC_CAPS_XM2022 : NANOSIC_CAPS;
	u8 value = (xm2022 ? 0 : 0xfc) | devices->caps_lock;
	int ret;

	lockdep_assert_held(&lights_lock);
	ret = nanosic_send_command(0x31, FIELD_176X, cmd, value);
	if (retry && READ_ONCE(attached))
		mod_delayed_work(system_wq, &devices->caps_retry, msecs_to_jiffies(50));
	return ret;
}

static void nanosic_retry_caps(struct work_struct *work)
{
	struct nanosic_input_devices *devices =
		container_of(to_delayed_work(work), struct nanosic_input_devices, caps_retry);

	mutex_lock(&lights_lock);
	nanosic_set_caps(devices, false);
	mutex_unlock(&lights_lock);
}

static int nanosic_backlight_set(struct led_classdev *led,
				 enum led_brightness brightness)
{
	struct nanosic_input_devices *devices =
		container_of(led, struct nanosic_input_devices, backlight);
	int ret;

	mutex_lock(&lights_lock);
	devices->brightness = brightness;
	ret = nanosic_send_command(0x31, FIELD_176X, NANOSIC_BACKLIGHT, brightness);
	mutex_unlock(&lights_lock);
	return ret;
}

/* Checksum and payload length were verified by the I2C parser. */
void Nanosic_input_light_report(const u8 *packet)
{
	struct nanosic_input_devices *devices;
	u8 cmd = packet[4], len = packet[5], value = packet[6];
	bool version = packet[1] == 0x30 && packet[2] == FIELD_803X &&
		       cmd == 0x01 && len >= 17;
	bool restore, ack;

	if (packet[3] != FIELD_HOST || !len)
		return;

	restore = (cmd == 0x28 && len == 1 && value == 1) ||
		  (cmd == 0x24 && value <= 1) ||
		  (cmd == 0x20 && len == 1 && value == 0x36);
	ack = (cmd == NANOSIC_CAPS || cmd == NANOSIC_CAPS_XM2022) && len == 1;
	if (!version && (packet[1] != 0x31 || packet[2] != FIELD_176X ||
			 (!restore && !ack)))
		return;

	mutex_lock(&gInputDevicesLock);
	devices = rcu_dereference_protected(gInputDevices,
					    lockdep_is_held(&gInputDevicesLock));
	mutex_lock(&lights_lock);
	if (version)
		xm2022 = !memcmp(packet + 7, "XM2022", 6);

	if (!devices || !devices->lights_active)
		goto out;

	if (ack) {
		if (cmd == (xm2022 ? NANOSIC_CAPS_XM2022 : NANOSIC_CAPS) &&
		    value == ((xm2022 ? 0 : 0xfc) | devices->caps_lock))
			cancel_delayed_work(&devices->caps_retry);
	} else {
		/* Resync after a late MCU reply, keyboard wake or firmware reset. */
		nanosic_set_caps(devices, true);
		if (restore && devices->has_backlight)
			nanosic_send_command(0x31, FIELD_176X, NANOSIC_BACKLIGHT,
					     devices->brightness);
	}
out:
	mutex_unlock(&lights_lock);
	mutex_unlock(&gInputDevicesLock);
}

static int Nanosic_input_hid_start(struct hid_device *hid)
{
	struct nano_input_create_dev *ev = hid->driver_data;
	struct nanosic_input_devices *devices = ev->keyboard;
	struct led_classdev *led;
	int ret;

	if (!devices)
		return 0;

	/* Input core suppresses the first LED_CAPSL event if it is already off. */
	mutex_lock(&lights_lock);
	devices->lights_active = true;
	devices->caps_lock = false;
	nanosic_set_caps(devices, true);
	mutex_unlock(&lights_lock);
	if (!devices->has_backlight)
		return 0;

	/* InputReader scans the HID's LEDs as soon as the input node appears. */
	led = &devices->backlight;
	nanosic_backlight_set(led, LED_OFF);
	led->name = "xiaomi::kbd_backlight";
	led->flags = LED_HW_PLUGGABLE;
	led->max_brightness = 100;
	led->brightness_set_blocking = nanosic_backlight_set;
	ret = led_classdev_register(&hid->dev, led);
	if (ret) {
		hid_warn(hid, "Could not register keyboard backlight: %d\n", ret);
		led->dev = NULL;
	}
	return 0;
}

static void Nanosic_input_hid_stop(struct hid_device *hid)
{
	struct nano_input_create_dev *ev = hid->driver_data;
	struct nanosic_input_devices *devices = ev->keyboard;
	struct led_classdev *led;

	hid->claimed = 0;
	if (!devices)
		return;

	mutex_lock(&lights_lock);
	devices->lights_active = false;
	if (devices->caps_lock) {
		devices->caps_lock = false;
		nanosic_set_caps(devices, false);
	}
	mutex_unlock(&lights_lock);
	cancel_delayed_work_sync(&devices->caps_retry);

	led = &devices->backlight;
	if (led->dev) {
		/* Block stores before the LED core queues and drains its final off. */
		mutex_lock(&led->led_access);
		led->flags |= LED_SYSFS_DISABLE;
		mutex_unlock(&led->led_access);
		led_classdev_unregister(led);
		led->dev = NULL;
	}
}

/** ************************************************************************//**
 *  @func Nanosic_input_hid_open
 *
 *  @brief
 *
 ** */
static int
Nanosic_input_hid_open(struct hid_device *hid)
{
    //dbgprint(DEBUG_LEVEL,"**** Nanosic_input_hid_open ****\n");
    return 0;
}

/** ************************************************************************//**
 *  @func Nanosic_input_hid_close
 *
 *  @brief
 *
 ** */
static void
Nanosic_input_hid_close(struct hid_device *hid)
{
    //dbgprint(DEBUG_LEVEL,"**** Nanosic_input_hid_close ****\n");
}

/** ************************************************************************//**
 *  @func Nanosic_input_hid_parse
 *
 *  @brief  OK
 *
 ** */
static int
Nanosic_input_hid_parse(struct hid_device *hid)
{
	struct nano_input_create_dev* ev = hid->driver_data;
    //dbgprint(DEBUG_LEVEL,"**** Nanosic_input_hid_parse ****\n");
	return hid_parse_report(hid, ev->rd_data, ev->rd_size);
}

/* hid-input converts EV_LED / LED_CAPSL to bit 1 of report 5. */
static int Nanosic_input_set_report(struct hid_device *hid, u8 *buf, size_t size)
{
	struct nano_input_create_dev *ev = hid->driver_data;
	struct nanosic_input_devices *devices = ev->keyboard;
	int ret;

	if (!devices || !buf || size != 2 || buf[0] != 0x05)
		return -EINVAL;

	mutex_lock(&lights_lock);
	if (!devices->lights_active) {
		mutex_unlock(&lights_lock);
		return -ENODEV;
	}
	devices->caps_lock = !!(buf[1] & BIT(1));
	ret = nanosic_set_caps(devices, true);
	mutex_unlock(&lights_lock);
	return ret < 0 ? ret : (int)size;
}

static int Nanosic_input_raw_request(struct hid_device *hid, unsigned char reportnum,
				     u8 *buf, size_t len, unsigned char rtype, int reqtype)
{
	if (rtype == HID_OUTPUT_REPORT && reqtype == HID_REQ_SET_REPORT)
		return Nanosic_input_set_report(hid, buf, len);

	return len;
}

static struct hid_ll_driver Nanosic_hid_ll_driver = {
	.start = Nanosic_input_hid_start,       /*call on probe dev*/
	.stop  = Nanosic_input_hid_stop,        /*call on remove dev*/
	.open  = Nanosic_input_hid_open,        /*call on input layer open*/
	.close = Nanosic_input_hid_close,       /*call on i input layer close*/
	.parse = Nanosic_input_hid_parse,       /*copy report map description*/
	.raw_request = Nanosic_input_raw_request,
	.output_report = Nanosic_input_set_report,
};

/** ************************************************************************//**
 *  @func Nanosic_input_create
 *
 *  @brief
 *
 ** */
static struct hid_device *
Nanosic_input_create(struct nano_input_create_dev* ev)
{
	struct hid_device *hid = NULL;
	int ret;

	hid = hid_allocate_device();
	if (IS_ERR(hid))
		return hid;
	if (!hid)
		return ERR_PTR(-ENOMEM);

    strncpy(hid->name, ev->name, 127);
    hid->name[127] = 0;
    strncpy(hid->phys, ev->phys, 63);
    hid->phys[63] = 0;
    strncpy(hid->uniq, ev->uniq, 63);
    hid->uniq[63] = 0;

    hid->ll_driver = &Nanosic_hid_ll_driver;
    hid->bus = ev->bus;
    hid->vendor = ev->vendor;
    hid->product = ev->product;
    hid->version = ev->version;
    hid->country = ev->country;
    hid->driver_data = ev;
    hid->dev.parent = NULL;

    ret = hid_add_device(hid);
    if (ret) {
        hid_err(hid, "Cannot register HID device\n");
        goto err_hid;
    }

    return hid;

err_hid:

	hid_destroy_device(hid);
	return ERR_PTR(ret);
}

static void
Nanosic_input_destroy(struct nanosic_input_devices *devices)
{
	if (!devices)
		return;

	if (!IS_ERR_OR_NULL(devices->consumer))
		hid_destroy_device(devices->consumer);
	if (!IS_ERR_OR_NULL(devices->touch))
		hid_destroy_device(devices->touch);
	if (!IS_ERR_OR_NULL(devices->mouse))
		hid_destroy_device(devices->mouse);
	if (!IS_ERR_OR_NULL(devices->keyboard))
		hid_destroy_device(devices->keyboard);

	kfree(devices);
}

/** ************************************************************************//**
 *  @func Nanosic_input_register
 *
 *  @brief register hid virtual device { 注册对应的input 虚拟设备 }
 *
 ** */
static int nanosic_input_register(bool backlight)
{
	struct nanosic_input_devices *devices;
	int ret = 0;

	lockdep_assert_held(&gInputDevicesLock);

	/* Discard reports from any previous input device instance. */
	Nanosic_cache_clear();

	devices = kzalloc(sizeof(*devices), GFP_KERNEL);
	if (!devices)
		return -ENOMEM;

	devices->keyboard_info = gKeyboardDevice;
	devices->keyboard_info.keyboard = devices;
	devices->has_backlight = backlight;
	INIT_DELAYED_WORK(&devices->caps_retry, nanosic_retry_caps);
	devices->keyboard = Nanosic_input_create(&devices->keyboard_info);
	if (IS_ERR_OR_NULL(devices->keyboard))
		goto err_destroy;

	devices->mouse = Nanosic_input_create(&gMouseDevice);
	if (IS_ERR_OR_NULL(devices->mouse))
		goto err_destroy;

	devices->touch = Nanosic_input_create(&gTouchDevice);
	if (IS_ERR_OR_NULL(devices->touch))
		goto err_destroy;

	devices->consumer = Nanosic_input_create(&gConsumerDevice);
	if (IS_ERR_OR_NULL(devices->consumer))
		goto err_destroy;

	rcu_assign_pointer(gInputDevices, devices);
	dbgprint(DEBUG_LEVEL, "input create ok\n");
	return 0;

err_destroy:
	if (IS_ERR(devices->consumer))
		ret = PTR_ERR(devices->consumer);
	else if (IS_ERR(devices->touch))
		ret = PTR_ERR(devices->touch);
	else if (IS_ERR(devices->mouse))
		ret = PTR_ERR(devices->mouse);
	else if (IS_ERR(devices->keyboard))
		ret = PTR_ERR(devices->keyboard);
	else
		ret = -ENODEV;

	Nanosic_input_destroy(devices);
	dbgprint(ERROR_LEVEL, "input create err: %d\n", ret);
	return ret;
}

static void nanosic_input_disable(void)
{
	struct nanosic_input_devices *devices;

	lockdep_assert_held(&gInputDevicesLock);
	input_owner = NULL;
	devices = rcu_dereference_protected(gInputDevices,
					    lockdep_is_held(&gInputDevicesLock));
	if (!devices)
		return;

	rcu_assign_pointer(gInputDevices, NULL);
	synchronize_rcu();
	Nanosic_cache_clear();
	Nanosic_input_destroy(devices);
}

void Nanosic_input_attach(void)
{
	mutex_lock(&gInputDevicesLock);
	if (!attached) {
		Nanosic_chardev_flush();
		attachment_generation++;
		if (!attachment_generation)
			attachment_generation++;
		xm2022 = false;
		WRITE_ONCE(attached, true);
		/* Query the controller even when no userspace diagnostics are running. */
		nanosic_send_command(0x30, FIELD_803X, 0x01, 0);
	}
	mutex_unlock(&gInputDevicesLock);
}

u32 Nanosic_input_generation(void)
{
	u32 generation;

	mutex_lock(&gInputDevicesLock);
	generation = attached ? attachment_generation : 0;
	mutex_unlock(&gInputDevicesLock);
	return generation;
}

int Nanosic_input_set(void *client, const struct nanosic_input_request *request)
{
	bool backlight = request->flags & NANOSIC_INPUT_BACKLIGHT;
	struct nanosic_input_devices *devices;
	int ret = 0;

	if (request->flags & ~(NANOSIC_INPUT_ENABLED | NANOSIC_INPUT_BACKLIGHT))
		return -EINVAL;

	mutex_lock(&gInputDevicesLock);
	if (!attached || request->generation != attachment_generation) {
		ret = -ESTALE;
	} else if (input_owner && input_owner != client) {
		ret = -EBUSY;
	} else if (!(request->flags & NANOSIC_INPUT_ENABLED)) {
		nanosic_input_disable();
	} else {
		devices = rcu_dereference_protected(gInputDevices,
						    lockdep_is_held(&gInputDevicesLock));
		if (devices && devices->has_backlight != backlight) {
			/* A late version report can identify a backlit model. */
			nanosic_input_disable();
			devices = NULL;
		}
		if (!devices)
			ret = nanosic_input_register(backlight);
		if (!ret)
			input_owner = client;
	}
	mutex_unlock(&gInputDevicesLock);
	return ret;
}

void Nanosic_input_close(void *client)
{
	mutex_lock(&gInputDevicesLock);
	if (input_owner == client)
		nanosic_input_disable();
	mutex_unlock(&gInputDevicesLock);
}

int Nanosic_input_release(void)
{
	mutex_lock(&gInputDevicesLock);
	if (attached)
		Nanosic_chardev_flush();
	WRITE_ONCE(attached, false);
	nanosic_input_disable();
	mutex_unlock(&gInputDevicesLock);
	return 0;
}

bool
Nanosic_input_enabled(void)
{
	return rcu_access_pointer(gInputDevices) != NULL;
}
