/*
 * s3hid_hid.c
 *
 * QNX HID server client for SDL, written against the hiddi client API the
 * way QNX documents it (see https://gitlab.com/qnx/projects/hid-input-demo).
 *
 * One device context per HID device (devno), so a keyboard, a mouse and any
 * number of gamepads can be attached at the same time; every joystick/mouse
 * event carries the device number in the payload.
 *
 * Compared with the old single-device implementation that this file used to
 * contain:
 *
 *   - axis and button descriptors are collected per device and per report,
 *     so two gamepads cannot inherit each other's axes;
 *   - values are decoded from the field width in the report descriptor
 *     (sign extension plus logical min/max clamping) instead of masking the
 *     value with logical maximum, which is only correct when maximum is
 *     2^n - 1;
 *   - report instances are enumerated until hidd_get_report_instance()
 *     stops returning EOK, including nested collections, so devices whose
 *     buttons and axes live in different reports work;
 *   - button state is collected per report and merged across all reports of
 *     a device, and each report's button usages get their own range, so
 *     devices that split buttons over several reports work;
 *   - axes are assigned contiguous SDL indices in HID usage order and scaled
 *     from their logical range to the signed 16-bit range SDL expects, so a
 *     device with a sparse or non-8-bit axis set works too;
 *   - a module that registers after the device was already inserted still
 *     gets its reports attached.
 *
 * Exported API (devi_hid_init, devi_hid_server_connect,
 * devi_hid_server_disconnect, devi_hid_register_client,
 * devi_unregister_hid_client) is used by s3hid_devi.c.
 *
 * Not implemented on purpose:
 *   - touchscreen / absolute pointer collections (touch comes from the HMI
 *     message queue, see qnx_touch.c);
 *   - consumer control collections (nothing registers a CONTROL module);
 *   - device control (devctl); nothing calls it;
 *   - key repeat (SDL2 has no repeat generator; Half-Life treats keys as
 *     held buttons, so press/release transitions are enough).
 */

#include "../../SDL_internal.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/queue.h>

#include "s3hid_hid_c.h"

#ifndef EOK
#define EOK 0
#endif

/* X, Y, Z, Rx, Ry, Rz */
#define HID_AXES            JOYSTICK_AXIS_MAX
/* A boot keyboard report carries 6 usages; leave room for NKRO reports. */
#define MAX_KEYS            32
#define MAX_REPORTS_PER_DEV 16
#define MAX_TREE_DEPTH      4

#define CLASS_KBD   (1u << 0)
#define CLASS_MOUSE (1u << 1)
#define CLASS_JOY   (1u << 2)
#define CLASS_ALL   (CLASS_KBD | CLASS_MOUSE | CLASS_JOY)

typedef struct device device_t;
typedef struct module module_t;
typedef struct report report_t;

/* One HID field as described by the report descriptor. */
typedef struct axis_desc {
	uint8_t bits;		/* field width in bits, 0 == field absent */
	int32_t minimum;	/* logical minimum */
	int32_t maximum;	/* logical maximum */
} axis_desc_t;

/*
 * One attached input report. Allocated by hidd_report_attach() and passed
 * back to us as the "user" pointer of the report callback.
 */
struct report {
	TAILQ_ENTRY(report) link;

	struct hidd_report *handle;
	struct hidd_report_instance *instance;
	struct hidd_collection *collection;
	device_t *dev;
	uint8_t cls;

	axis_desc_t axis[HID_AXES];
	axis_desc_t hat;

	/* Relative pointer fields, CLASS_MOUSE only */
	axis_desc_t x, y, wheel;

	/* Button fields, CLASS_JOY only.  Button usages are numbered from 1
	 * in every report, so each report gets its own slice of the device
	 * button state. */
	uint16_t nbuttons;
	uint16_t button_base;
	uint64_t buttons;	/* state carried by this report */

	uint8_t has_buttons;
	uint8_t relevant;	/* report carries fields of this class */
};

struct device {
	TAILQ_ENTRY(device) link;

	hidd_device_instance_t *instance;
	struct hidd_connection *conn;
	uint32_t devno;
	uint32_t vendor_id, product_id, version;

	struct hidd_collection **roots;
	uint16_t nroots;

	uint32_t attached;	/* bitmask of CLASS_*, reports already attached */
	uint8_t joy_announced;

	/* Joystick reports of this device, so button state can be merged
	 * across reports. */
	TAILQ_HEAD(, report) reports;

	/* Joystick state, kept per device and sent as a whole on every report */
	joystick_attrib_t attr;
	axis_desc_t axis[HID_AXES];
	uint8_t axis_index[HID_AXES];	/* SDL index for each present usage */
	int32_t axis_value[HID_AXES];
	uint32_t hat;
	uint64_t buttons;

	/* Keyboard state */
	uint16_t keys[MAX_KEYS];
	uint16_t nkeys;
};

struct module {
	TAILQ_ENTRY(module) link;
	input_module_t *input;
	int ndev;		/* HIDD_CONNECT_WILDCARD or device number */
};

static struct hidd_connection *g_conn;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static TAILQ_HEAD(, module) g_modules = TAILQ_HEAD_INITIALIZER(g_modules);
static TAILQ_HEAD(, device) g_devices = TAILQ_HEAD_INITIALIZER(g_devices);
static int g_ready;

/* ------------------------------------------------------------------ */
/* helpers                                                            */
/* ------------------------------------------------------------------ */

static uint8_t field_bits(const hidd_report_props_t *prop)
{
	uint16_t bits = prop->report_size;

	if (bits == 0) {
		bits = 8;
	}

	return (bits > 32) ? 32 : (uint8_t)bits;
}

/*
 * Fill a field description. If the descriptor does not describe a usable
 * range, derive one from the field width so clamping stays harmless.
 */
static void field_desc(axis_desc_t *desc, const hidd_report_props_t *prop)
{
	desc->bits = field_bits(prop);
	desc->minimum = prop->logical_min;
	desc->maximum = prop->logical_max;

	if (desc->maximum <= desc->minimum) {
		if (desc->minimum < 0) {
			desc->maximum = (desc->bits == 32) ? INT32_MAX
							  : (1 << (desc->bits - 1)) - 1;
		} else {
			desc->maximum = (desc->bits >= 31) ? INT32_MAX
							  : (1 << desc->bits) - 1;
		}
	}
}

/*
 * hidd_get_usage_value() returns the raw field including the padding bits
 * around it, which is why the old code masked it with logical maximum. Use
 * the real field width instead and sign extend when the field is signed.
 */
static int32_t field_value(uint32_t raw, const axis_desc_t *desc)
{
	uint32_t mask, value;
	int32_t result;

	if (desc->bits == 0) {
		return 0;
	}

	mask = (desc->bits == 32) ? 0xffffffffu : ((1u << desc->bits) - 1u);
	value = raw & mask;
	result = (int32_t)value;

	if (desc->minimum < 0 && desc->bits < 32 &&
	    (value & (1u << (desc->bits - 1)))) {
		result = (int32_t)(value | ~mask);
	}

	if (result < desc->minimum) {
		result = desc->minimum;
	}
	if (result > desc->maximum) {
		result = desc->maximum;
	}

	return result;
}

/*
 * Scale a field from its logical range to the signed 16-bit range SDL uses.
 * Doing it here keeps the joystick driver free of assumptions about field
 * width or about the range being 0..255.
 *
 * A field whose logical minimum is negative is a centered (signed) axis, so
 * zero must stay at zero; an unsigned field is unipolar (a trigger or a
 * slider), and its whole range is spread over -32768..32767.
 */
static int32_t axis_to_sdl(int32_t value, const axis_desc_t *desc)
{
	if (desc->bits == 0) {
		return 0;
	}

	if (desc->minimum < 0) {
		int64_t span;

		if (value < 0) {
			span = -(int64_t)desc->minimum;
			if (value < desc->minimum) {
				value = desc->minimum;
			}
			return span ? (int32_t)(((int64_t)value * 32768) / span)
				    : 0;
		}

		span = desc->maximum;
		if (value > desc->maximum) {
			value = desc->maximum;
		}
		return span ? (int32_t)(((int64_t)value * 32767) / span) : 0;
	}

	{
		int64_t span = (int64_t)desc->maximum - desc->minimum;
		int64_t v;

		if (span <= 0) {
			return -32768;
		}

		v = (int64_t)value - desc->minimum;
		if (v < 0) {
			v = 0;
		} else if (v > span) {
			v = span;
		}

		return (int32_t)((v * 65535) / span - 32768);
	}
}

static int module_wants(const module_t *mod, uint8_t cls)
{
	int type = mod->input->type;

	switch (cls) {
	case CLASS_JOY:
		return (type & (DEVI_CLASS_JOYSTICK | DEVI_CLASS_GAMEPAD)) != 0;
	case CLASS_MOUSE:
		return (type & DEVI_CLASS_REL) != 0;
	case CLASS_KBD:
		return (type & DEVI_CLASS_KBD) != 0;
	default:
		return 0;
	}
}

static int module_matches(const module_t *mod, uint32_t devno)
{
	return mod->ndev == HIDD_CONNECT_WILDCARD ||
	       (uint32_t)mod->ndev == devno;
}

static int somebody_wants(uint8_t cls, uint32_t devno)
{
	module_t *mod;

	TAILQ_FOREACH(mod, &g_modules, link) {
		if (module_matches(mod, devno) && module_wants(mod, cls)) {
			return 1;
		}
	}

	return 0;
}

/* ------------------------------------------------------------------ */
/* report scanning                                                    */
/* ------------------------------------------------------------------ */

static void scan_joystick_report(device_t *dev, report_t *rep)
{
	hidd_report_props_t *props;
	uint16_t nprops = 0, len, nbuttons = 0;
	uint16_t max_button_usage = 0;
	uint8_t button_page = 0;
	int i;

	if (hidd_get_num_props(rep->instance, &nprops) != EOK || nprops == 0) {
		return;
	}

	props = (hidd_report_props_t *)calloc(nprops, sizeof(*props));
	if (!props) {
		return;
	}

	len = nprops * sizeof(*props);
	if (hidd_get_report_props(rep->instance, props, &len) == EOK) {
		for (i = 0; i < nprops; ++i) {
			hidd_report_props_t *prop = &props[i];
			uint16_t u;

			SDL_LogDebug(SDL_LOG_CATEGORY_INPUT, "S3_HID: dev %u rep %u prop %d page 0x%04x usage 0x%04x..0x%04x size %u count %u logical %d..%d flags 0x%x",
				dev->devno, prop->report_id, i,
				prop->usage_page, prop->usage_min, prop->usage_max,
				prop->report_size, prop->report_count,
				prop->logical_min, prop->logical_max,
				prop->data_properties);

			if (prop->usage_page == HIDD_PAGE_BUTTONS) {
				button_page = 1;
				if (prop->usage_max > max_button_usage) {
					max_button_usage = prop->usage_max;
				}
				continue;
			}

			if (prop->usage_page != HIDD_PAGE_DESKTOP) {
				continue;
			}

			/* Variable fields have usage_min == usage_max == usage */
			for (u = prop->usage_min; u <= prop->usage_max; ++u) {
				if (u >= HIDD_USAGE_X && u <= HIDD_USAGE_RZ) {
					int slot = u - HIDD_USAGE_X;

					field_desc(&rep->axis[slot], prop);
					rep->relevant = 1;

					if (!dev->axis[slot].bits) {
						dev->axis[slot] = rep->axis[slot];
					}
				} else if (u == HIDD_USAGE_HAT_SWITCH) {
					field_desc(&rep->hat, prop);
					rep->relevant = 1;
					dev->attr.has_hat = 1;
				}

				if (u == 0xffff) {
					break;	/* usage_max == 0xffff */
				}
			}
		}
	}

	free(props);

	if (button_page) {
		rep->relevant = 1;
		rep->has_buttons = 1;

		/*
		 * hidd_num_buttons() counts every 1-bit variable field in the
		 * report, including vendor-defined bits and hat states.  SDL
		 * decodes only HIDD_PAGE_BUTTONS usages, so that count would
		 * create phantom button slots that never change (e.g. the
		 * DualSense reports 15 real buttons as 35).  Prefer the
		 * Button-page usage range; fall back to hidd_num_buttons()
		 * for descriptors with a wildcard or zero usage range.
		 */
		if (max_button_usage > 0 && max_button_usage < 0xffff) {
			nbuttons = max_button_usage;
		} else if (hidd_num_buttons(rep->instance, &nbuttons) != EOK ||
			   !nbuttons) {
			nbuttons = max_button_usage;
		}

		if (nbuttons > JOYSTICK_BUTTON_MAX) {
			nbuttons = JOYSTICK_BUTTON_MAX;
		}
		rep->nbuttons = nbuttons;
	}
}

static void scan_mouse_report(report_t *rep)
{
	hidd_report_props_t *props;
	uint16_t nprops = 0, len;
	uint16_t nbuttons = 0;
	int i;

	if (hidd_get_num_props(rep->instance, &nprops) != EOK || nprops == 0) {
		return;
	}

	props = (hidd_report_props_t *)calloc(nprops, sizeof(*props));
	if (!props) {
		return;
	}

	len = nprops * sizeof(*props);
	if (hidd_get_report_props(rep->instance, props, &len) == EOK) {
		for (i = 0; i < nprops; ++i) {
			hidd_report_props_t *prop = &props[i];

			if (prop->usage_page == HIDD_PAGE_BUTTONS) {
				rep->has_buttons = 1;
				rep->relevant = 1;
				continue;
			}

			if (prop->usage_page != HIDD_PAGE_DESKTOP) {
				continue;
			}

			if (!(prop->data_properties & HIDD_DATA_RELATIVE)) {
				continue;	/* absolute: a touchscreen */
			}

			switch (prop->usage_min) {
			case HIDD_USAGE_X:
				field_desc(&rep->x, prop);
				rep->relevant = 1;
				break;
			case HIDD_USAGE_Y:
				field_desc(&rep->y, prop);
				rep->relevant = 1;
				break;
			case HIDD_USAGE_WHEEL:
			case HIDD_USAGE_Z:
				field_desc(&rep->wheel, prop);
				rep->relevant = 1;
				break;
			default:
				break;
			}
		}
	}

	if (rep->has_buttons && hidd_num_buttons(rep->instance, &nbuttons) != EOK) {
		rep->has_buttons = 0;
	}

	free(props);
}

static void scan_keyboard_report(report_t *rep)
{
	uint16_t nbuttons = 0;

	if (hidd_num_buttons(rep->instance, &nbuttons) == EOK && nbuttons) {
		rep->has_buttons = 1;
		rep->relevant = 1;
	}
}

/* ------------------------------------------------------------------ */
/* attaching reports                                                  */
/* ------------------------------------------------------------------ */

static int report_seen(struct hidd_report_instance **seen, int nseen,
		       struct hidd_report_instance *instance)
{
	int i;

	for (i = 0; i < nseen; ++i) {
		if (seen[i] == instance) {
			return 1;
		}
	}

	return 0;
}

static void scan_report(device_t *dev, report_t *rep)
{
	switch (rep->cls) {
	case CLASS_JOY:
		scan_joystick_report(dev, rep);
		break;
	case CLASS_MOUSE:
		scan_mouse_report(rep);
		break;
	case CLASS_KBD:
		scan_keyboard_report(rep);
		break;
	default:
		break;
	}
}

static int attach_tree(device_t *dev, struct hidd_collection *collection,
		       uint8_t cls, struct hidd_report_instance **seen,
		       int *nseen, int depth)
{
	struct hidd_collection **children;
	struct hidd_report_instance *instance;
	struct hidd_report *handle;
	report_t *rep;
	uint16_t nchildren;
	int i, attached = 0;

	if (depth > MAX_TREE_DEPTH) {
		return 0;
	}

	for (i = 0; hidd_get_report_instance(collection, i, HID_INPUT_REPORT,
					     &instance) == EOK; ++i) {
		if (report_seen(seen, *nseen, instance)) {
			continue;
		}

		if (hidd_report_attach(dev->conn, dev->instance, instance, 0,
				       sizeof(*rep), &handle) != EOK) {
			continue;
		}

		rep = (report_t *)hidd_report_extra(handle);
		memset(rep, 0, sizeof(*rep));
		rep->handle = handle;
		rep->instance = instance;
		rep->collection = collection;
		rep->dev = dev;
		rep->cls = cls;

		scan_report(dev, rep);

		if (*nseen < MAX_REPORTS_PER_DEV) {
			seen[(*nseen)++] = instance;
		}
		if (rep->relevant) {
			attached++;
		}

		/*
		 * Button usages restart at 1 in every report, so give each
		 * report its own slice of the device button state.  Reports
		 * of a device are merged in handle_joystick().
		 */
		if (rep->cls == CLASS_JOY && rep->relevant) {
			uint32_t total;

			rep->button_base = dev->attr.nButtons;
			total = (uint32_t)dev->attr.nButtons + rep->nbuttons;
			if (total > JOYSTICK_BUTTON_MAX) {
				total = JOYSTICK_BUTTON_MAX;
			}
			dev->attr.nButtons = (uint16_t)total;

			TAILQ_INSERT_TAIL(&dev->reports, rep, link);
		}
	}

	/* This is a sub-collection search: pass NULL as the device and
	 * the collection as the search root.  The returned array is a
	 * library-owned scratch buffer that the recursive calls overwrite,
	 * so copy the handles before recursing. */
	if (hidd_get_collections(NULL, collection, &children, &nchildren) == EOK) {
		struct hidd_collection **kids =
			calloc(nchildren ? nchildren : 1, sizeof(*kids));

		if (kids) {
			memcpy(kids, children, nchildren * sizeof(*kids));
			for (i = 0; i < nchildren; ++i) {
				if (!kids[i]) {
					continue;
				}
				attached += attach_tree(dev, kids[i], cls, seen,
							nseen, depth + 1);
			}
			free(kids);
		}
	}

	return attached;
}

static void call_insertion(device_t *dev)
{
	module_t *mod;

	TAILQ_FOREACH(mod, &g_modules, link) {
		if (!module_matches(mod, dev->devno) ||
		    !module_wants(mod, CLASS_JOY)) {
			continue;
		}

		if (mod->input->insertion) {
			mod->input->insertion(mod->input, sizeof(dev->attr),
					      &dev->attr);
		}
	}
}

/*
 * Assign the SDL axis index of every present axis.  The mappings in
 * SDL_gamecontrollerdb.h index joystick axes in HID usage order
 * (X, Y, Z, Rx, Ry, Rz -> a0..a5), so the driver has to use that order as
 * well and not the order in which the report descriptor happens to list the
 * fields.  A descriptor that lists Rz before Rx/Ry would otherwise move the
 * right stick onto the left trigger axis and vice versa.
 */
static void finalize_axis_indices(device_t *dev)
{
	uint8_t n = 0;
	int slot;

	for (slot = 0; slot < HID_AXES; ++slot) {
		if (dev->axis[slot].bits) {
			dev->axis_index[slot] = n++;
		} else {
			dev->axis_index[slot] = 0;
		}
	}

	dev->attr.naxis = n;
}

static void attach_class(device_t *dev, struct hidd_collection *root,
			 uint8_t cls)
{
	struct hidd_report_instance *seen[MAX_REPORTS_PER_DEV];
	int nseen = 0;
	int attached;

	if (dev->attached & cls) {
		return;
	}

	if (!somebody_wants(cls, dev->devno)) {
		return;	/* retried when a module registers */
	}

	dev->attr.devno = dev->devno;
	dev->attr.vendor_id = dev->vendor_id;
	dev->attr.product_id = dev->product_id;
	dev->attr.version = dev->version;

	attached = attach_tree(dev, root, cls, seen, &nseen, 0);

	SDL_LogDebug(SDL_LOG_CATEGORY_INPUT, "S3_HID: dev %u vid %04x pid %04x ver %04x class 0x%x reports %d",
		dev->devno, dev->vendor_id, dev->product_id, dev->version,
		cls, attached);

	if (cls == CLASS_JOY) {
		finalize_axis_indices(dev);
	}

	SDL_LogDebug(SDL_LOG_CATEGORY_INPUT, "S3_HID: dev %u class 0x%x: %d report(s)",
		dev->devno, cls, attached);

	dev->attached |= cls;

	if (cls == CLASS_JOY && attached > 0 && !dev->joy_announced) {
		dev->joy_announced = 1;

		SDL_LogDebug(SDL_LOG_CATEGORY_INPUT, "S3_HID: joystick %u, %u axes, %u buttons, hat %u",
			dev->devno, dev->attr.naxis,
			dev->attr.nButtons, dev->attr.has_hat);

		call_insertion(dev);
	}
}

/*
 * An absolute pointer collection is a touchscreen; those are handled through
 * the HMI message queue. Only collections that describe relative X/Y are
 * treated as mice.
 */
static int collection_has_relative(hidd_device_instance_t *instance,
				   struct hidd_collection *collection,
				   int depth)
{
	struct hidd_collection **children;
	struct hidd_report_instance *report;
	hidd_report_props_t *props;
	uint16_t nchildren, nprops = 0, len;
	int i, j, found = 0;

	if (depth > MAX_TREE_DEPTH) {
		return 0;
	}

	for (i = 0; hidd_get_report_instance(collection, i, HID_INPUT_REPORT,
					     &report) == EOK && !found; ++i) {
		if (hidd_get_num_props(report, &nprops) != EOK || !nprops) {
			continue;
		}

		props = (hidd_report_props_t *)calloc(nprops, sizeof(*props));
		if (!props) {
			continue;
		}

		len = nprops * sizeof(*props);
		if (hidd_get_report_props(report, props, &len) == EOK) {
			for (j = 0; j < nprops; ++j) {
				if (props[j].data_properties &
				    HIDD_DATA_RELATIVE) {
					found = 1;
					break;
				}
			}
		}

		free(props);
	}

	if (!found && hidd_get_collections(NULL, collection, &children,
					   &nchildren) == EOK) {
		struct hidd_collection **kids =
			calloc(nchildren ? nchildren : 1, sizeof(*kids));

		if (kids) {
			memcpy(kids, children, nchildren * sizeof(*kids));
			for (i = 0; i < nchildren && !found; ++i) {
				if (kids[i]) {
					found = collection_has_relative(
						instance, kids[i], depth + 1);
				}
			}
			free(kids);
		}
	}

	return found;
}

/* Attach everything this device offers for the classes modules asked for. */
static void attach_device(device_t *dev)
{
	uint16_t page, usage, i;

	for (i = 0; i < dev->nroots; ++i) {
		if (!dev->roots[i]) {
			continue;
		}
		if (hidd_collection_usage(dev->roots[i], &page, &usage) != EOK) {
			continue;
		}

		SDL_LogDebug(SDL_LOG_CATEGORY_INPUT, "S3_HID: dev %u root page 0x%04x usage 0x%04x",
			dev->devno, page, usage);

		if (page != HIDD_PAGE_DESKTOP) {
			continue;
		}

		if (usage == HIDD_USAGE_JOYSTICK || usage == HIDD_USAGE_GAMEPAD) {
			attach_class(dev, dev->roots[i], CLASS_JOY);
		} else if (usage == HIDD_USAGE_KEYBOARD) {
			attach_class(dev, dev->roots[i], CLASS_KBD);
		} else if (usage == HIDD_USAGE_POINTER || usage == HIDD_USAGE_MOUSE) {
			if (collection_has_relative(dev->instance, dev->roots[i],
						    0)) {
				attach_class(dev, dev->roots[i], CLASS_MOUSE);
			}
		}
	}
}

/* ------------------------------------------------------------------ */
/* report handling                                                    */
/* ------------------------------------------------------------------ */

static void send_joystick(device_t *dev)
{
	joystick_raw_data_t raw;
	int16_t *fields[HID_AXES] = { &raw.x, &raw.y, &raw.z,
				      &raw.Rx, &raw.Ry, &raw.Rz };
	module_t *mod;
	int i;

	memset(&raw, 0, sizeof(raw));
	raw.devno = dev->devno;
	raw.button_state = dev->buttons;
	raw.hat_switch = dev->hat;

	for (i = 0; i < HID_AXES; ++i) {
		if (dev->axis[i].bits) {
			/* i is the HID usage slot (X, Y, Z, Rx, Ry, Rz);
			 * axis_index[] is the SDL axis it was assigned to.
			 * Send values by SDL index, not by usage slot:
			 * SDL axes have to be packed from 0, and descriptors
			 * are free to list usages in any order. */
			*fields[dev->axis_index[i]] =
				(int16_t)axis_to_sdl(dev->axis_value[i],
						     &dev->axis[i]);
		}
	}

	TAILQ_FOREACH(mod, &g_modules, link) {
		if (!module_matches(mod, dev->devno) ||
		    !module_wants(mod, CLASS_JOY) || !mod->input->input) {
			continue;
		}

		mod->input->input(mod->input, sizeof(raw), &raw);
	}
}

static void handle_joystick(device_t *dev, report_t *rep, void *report_data)
{
	uint16_t usages[JOYSTICK_BUTTON_MAX];
	uint16_t nbuttons = JOYSTICK_BUTTON_MAX;
	uint32_t raw;
	int i;

	if (rep->has_buttons &&
	    hidd_get_buttons(rep->instance, rep->collection, HIDD_PAGE_BUTTONS,
			     report_data, usages, &nbuttons) == EOK) {
		uint64_t mask = 0;
		uint32_t idx;

		for (i = 0; i < nbuttons; ++i) {
			if (usages[i] >= 1) {
				idx = (uint32_t)rep->button_base + usages[i] - 1;
				if (idx < JOYSTICK_BUTTON_MAX) {
					mask |= (uint64_t)1 << idx;
				}
			}
		}

		rep->buttons = mask;
	}

	/*
	 * Merge the button slices of all reports of this device.  A report
	 * only carries its own slice, so the state of the other reports has
	 * to be kept from their last callback.
	 */
	{
		report_t *r;
		uint64_t buttons = 0;

		TAILQ_FOREACH(r, &dev->reports, link) {
			buttons |= r->buttons;
		}
		dev->buttons = buttons;
	}

	for (i = 0; i < HID_AXES; ++i) {
		if (!rep->axis[i].bits) {
			continue;
		}

		if (hidd_get_usage_value(rep->instance, NULL, HIDD_PAGE_DESKTOP,
					 HIDD_USAGE_X + i, report_data,
					 &raw) == EOK) {
			dev->axis_value[i] = field_value(raw, &rep->axis[i]);
		}
	}

	if (rep->hat.bits &&
	    hidd_get_usage_value(rep->instance, NULL, HIDD_PAGE_DESKTOP,
				 HIDD_USAGE_HAT_SWITCH, report_data,
				 &raw) == EOK) {
		/* Do not apply logical min/max clamping here.  A 4-bit hat
		 * reports 8 for "centered", but many descriptors declare
		 * logical max 7; clamping 8 to 7 makes the D-pad permanently
		 * stuck in the up-left position.  Keep the raw field. */
		if (rep->hat.bits >= 32) {
			dev->hat = raw;
		} else {
			dev->hat = raw & ((1u << rep->hat.bits) - 1u);
		}
	}

	send_joystick(dev);
}

static void send_keyboard(device_t *dev, uint16_t state, uint16_t *usages,
			  uint16_t count)
{
	uint16_t buf[1 + MAX_KEYS];
	module_t *mod;
	uint16_t i;

	buf[0] = state;
	for (i = 0; i < count; ++i) {
		buf[1 + i] = usages[i];
	}

	TAILQ_FOREACH(mod, &g_modules, link) {
		if (!module_matches(mod, dev->devno) ||
		    !module_wants(mod, CLASS_KBD) || !mod->input->input) {
			continue;
		}

		mod->input->input(mod->input, (1 + count) * sizeof(uint16_t),
				  buf);
	}
}

static int key_contains(const uint16_t *keys, uint16_t nkeys, uint16_t usage)
{
	uint16_t i;

	for (i = 0; i < nkeys; ++i) {
		if (keys[i] == usage) {
			return 1;
		}
	}

	return 0;
}

static void handle_keyboard(device_t *dev, report_t *rep, void *report_data)
{
	uint16_t current[MAX_KEYS];
	uint16_t pressed[MAX_KEYS];
	uint16_t released[MAX_KEYS];
	uint16_t ncurrent = MAX_KEYS;
	uint16_t npressed = 0, nreleased = 0;
	uint16_t i;

	if (!rep->has_buttons ||
	    hidd_get_buttons(rep->instance, rep->collection,
			     HIDD_PAGE_KEYBOARD, report_data, current,
			     &ncurrent) != EOK) {
		return;
	}

	for (i = 0; i < ncurrent; ++i) {
		/* Europe 1 shares make/break codes with "\ |" */
		if (current[i] == 0x32) {
			current[i] = 0x31;
		}

		if (!key_contains(dev->keys, dev->nkeys, current[i])) {
			pressed[npressed++] = current[i];
		}
	}

	for (i = 0; i < dev->nkeys; ++i) {
		if (!key_contains(current, ncurrent, dev->keys[i])) {
			released[nreleased++] = dev->keys[i];
		}
	}

	if (npressed) {
		send_keyboard(dev, 1, pressed, npressed);
	}
	if (nreleased) {
		send_keyboard(dev, 0, released, nreleased);
	}

	memcpy(dev->keys, current, ncurrent * sizeof(current[0]));
	dev->nkeys = ncurrent;
}

static void handle_mouse(device_t *dev, report_t *rep, void *report_data)
{
	mouse_raw_data_t raw;
	uint16_t usages[MOUSE_BUTTON_MAX];
	uint16_t nbuttons = MOUSE_BUTTON_MAX;
	uint32_t value;
	module_t *mod;
	int i;

	memset(&raw, 0, sizeof(raw));

	if (rep->has_buttons &&
	    hidd_get_buttons(rep->instance, rep->collection, HIDD_PAGE_BUTTONS,
			     report_data, usages, &nbuttons) == EOK) {
		for (i = 0; i < nbuttons; ++i) {
			if (usages[i] >= 1 && usages[i] <= MOUSE_BUTTON_MAX) {
				raw.btnStates |= (uint16_t)(1u << (usages[i] - 1));
			}
		}
	}

	if (rep->x.bits &&
	    hidd_get_usage_value(rep->instance, NULL, HIDD_PAGE_DESKTOP,
				 HIDD_USAGE_X, report_data, &value) == EOK) {
		raw.x = (int16_t)field_value(value, &rep->x);
	}

	if (rep->y.bits &&
	    hidd_get_usage_value(rep->instance, NULL, HIDD_PAGE_DESKTOP,
				 HIDD_USAGE_Y, report_data, &value) == EOK) {
		raw.y = (int16_t)field_value(value, &rep->y);
	}

	if (rep->wheel.bits &&
	    (hidd_get_usage_value(rep->instance, NULL, HIDD_PAGE_DESKTOP,
				  HIDD_USAGE_WHEEL, report_data, &value) == EOK ||
	     hidd_get_usage_value(rep->instance, NULL, HIDD_PAGE_DESKTOP,
				  HIDD_USAGE_Z, report_data, &value) == EOK)) {
		raw.z = (int16_t)field_value(value, &rep->wheel);
	}

	TAILQ_FOREACH(mod, &g_modules, link) {
		if (!module_matches(mod, dev->devno) ||
		    !module_wants(mod, CLASS_MOUSE) || !mod->input->input) {
			continue;
		}

		mod->input->input(mod->input, sizeof(raw), &raw);
	}
}

/* ------------------------------------------------------------------ */
/* HID server callbacks                                               */
/* ------------------------------------------------------------------ */

static void hid_insertion(struct hidd_connection *connection,
			  hidd_device_instance_t *instance)
{
	device_t *dev;
	uint16_t nroots = 0;

	hidd_set_protocol(connection, instance, HID_PROTOCOL_REPORT);

	pthread_mutex_lock(&g_lock);

	TAILQ_FOREACH(dev, &g_devices, link) {
		if (dev->instance == instance) {
			pthread_mutex_unlock(&g_lock);
			return;	/* duplicate insertion */
		}
	}

	dev = (device_t *)calloc(1, sizeof(*dev));
	if (!dev) {
		pthread_mutex_unlock(&g_lock);
		return;
	}

	dev->instance = instance;
	dev->conn = connection;
	dev->devno = instance->devno;
	dev->vendor_id = instance->device_ident.vendor_id;
	dev->product_id = instance->device_ident.product_id;
	dev->version = 0;	/* device_ident.version is 0 on SYNC3 anyway */

	TAILQ_INIT(&dev->reports);

	{
		struct hidd_collection **tmp = NULL;

		if (hidd_get_collections(instance, NULL, &tmp, &nroots) != EOK ||
		    !tmp || !nroots) {
			free(dev);
			pthread_mutex_unlock(&g_lock);
			return;
		}

		/* The library returns a scratch array; copy the handles. */
		dev->roots = calloc(nroots, sizeof(*dev->roots));
		if (!dev->roots) {
			free(dev);
			pthread_mutex_unlock(&g_lock);
			return;
		}
		memcpy(dev->roots, tmp, nroots * sizeof(*dev->roots));
		dev->nroots = nroots;
	}

	SDL_LogDebug(SDL_LOG_CATEGORY_INPUT, "S3_HID: device %u inserted (%04x:%04x)",
		dev->devno, dev->vendor_id, dev->product_id);

	TAILQ_INSERT_TAIL(&g_devices, dev, link);

	attach_device(dev);

	pthread_mutex_unlock(&g_lock);
}

static void hid_removal(struct hidd_connection *connection,
			hidd_device_instance_t *instance)
{
	module_t *mod;
	device_t *dev;

	pthread_mutex_lock(&g_lock);

	TAILQ_FOREACH(dev, &g_devices, link) {
		if (dev->instance == instance) {
			break;
		}
	}

	if (!dev) {
		pthread_mutex_unlock(&g_lock);
		return;
	}

	SDL_LogDebug(SDL_LOG_CATEGORY_INPUT, "S3_HID: device %u removed", dev->devno);

	if (dev->joy_announced) {
		TAILQ_FOREACH(mod, &g_modules, link) {
			if (!module_matches(mod, dev->devno) ||
			    !module_wants(mod, CLASS_JOY)) {
				continue;
			}

			if (mod->input->removal) {
				mod->input->removal(mod->input,
						    sizeof(dev->attr),
						    &dev->attr);
			}
		}
	}

	TAILQ_REMOVE(&g_devices, dev, link);

	pthread_mutex_unlock(&g_lock);

	/*
	 * Detaching flushes this device's reports; nothing may touch dev
	 * afterwards, so it is unlinked above and released here.
	 */
	hidd_reports_detach(connection, instance);

	free(dev->roots);
	free(dev);
}

static void hid_report(struct hidd_connection *connection,
		       struct hidd_report *handle, void *report_data,
		       uint32_t report_len, uint32_t flags, void *user)
{
	report_t *rep = (report_t *)user;
	device_t *dev;

	(void)connection;
	(void)handle;
	(void)report_len;
	(void)flags;

	if (!rep || !rep->dev || !rep->relevant) {
		return;
	}

	pthread_mutex_lock(&g_lock);

	dev = rep->dev;

	switch (rep->cls) {
	case CLASS_JOY:
		handle_joystick(dev, rep, report_data);
		break;
	case CLASS_KBD:
		handle_keyboard(dev, rep, report_data);
		break;
	case CLASS_MOUSE:
		handle_mouse(dev, rep, report_data);
		break;
	default:
		break;
	}

	pthread_mutex_unlock(&g_lock);
}

static void hid_event(struct hidd_connection *connection,
		      hidd_device_instance_t *instance, uint16_t type)
{
	(void)connection;
	(void)instance;
	(void)type;
}

/* ------------------------------------------------------------------ */
/* public API (used by s3hid_devi.c)                                */
/* ------------------------------------------------------------------ */

/* Must be called before the other functions. */
void devi_hid_init(void)
{
	if (g_ready) {
		return;
	}

	TAILQ_INIT(&g_modules);
	TAILQ_INIT(&g_devices);
	g_conn = NULL;
	g_ready = 1;
}

/* Connect to the HID server, start receiving insertion/removal/reports. */
int devi_hid_server_connect(const char *serv_path_name)
{
	hidd_connect_parm_t parm = { NULL, HID_VERSION, HIDD_VERSION, 0, 0, 0, 0,
				     HIDD_CONNECT_WAIT };
	hidd_funcs_t funcs = { _HIDDI_NFUNCS, hid_insertion, hid_removal,
			       hid_report, hid_event };
	hidd_device_ident_t interest = { HIDD_CONNECT_WILDCARD,
					 HIDD_CONNECT_WILDCARD,
					 HIDD_CONNECT_WILDCARD };
	int rc;

	if (!g_ready) {
		devi_hid_init();
	}

	if (g_conn) {
		return EOK;	/* already connected */
	}

	parm.path = serv_path_name;
	parm.funcs = &funcs;
	parm.device_ident = &interest;

	/* Do not hold g_lock here: the server may call us back before
	 * hidd_connect() returns. */
	rc = hidd_connect(&parm, &g_conn);
	if (rc != EOK) {
		g_conn = NULL;
		SDL_LogInfo(SDL_LOG_CATEGORY_INPUT, "S3_HID: cannot connect to HID server: %s",
			strerror(rc));
		return rc;
	}

	SDL_LogInfo(SDL_LOG_CATEGORY_INPUT, "S3_HID: connected to %s",
		serv_path_name ? serv_path_name : "/dev/io-hid/");

	return EOK;
}

void devi_hid_server_disconnect(void)
{
	device_t *dev;

	if (!g_conn) {
		return;
	}

	hidd_disconnect(g_conn);
	g_conn = NULL;

	pthread_mutex_lock(&g_lock);
	while ((dev = TAILQ_FIRST(&g_devices)) != NULL) {
		TAILQ_REMOVE(&g_devices, dev, link);
		free(dev->roots);
		free(dev);
	}
	pthread_mutex_unlock(&g_lock);
}

/*
 * Register an input module. Works both before and after devices were
 * inserted: devices seen earlier get their reports attached now.
 */
void *devi_hid_register_client(input_module_t *input_module, int nDev)
{
	module_t *mod;

	if (!input_module) {
		return NULL;
	}

	pthread_mutex_lock(&g_lock);

	TAILQ_FOREACH(mod, &g_modules, link) {
		if (mod->input == input_module) {
			mod->ndev = nDev;
			pthread_mutex_unlock(&g_lock);
			return mod;
		}
	}

	mod = (module_t *)calloc(1, sizeof(*mod));
	if (mod) {
		mod->input = input_module;
		mod->ndev = nDev;
		TAILQ_INSERT_TAIL(&g_modules, mod, link);

		{
			device_t *dev;

			TAILQ_FOREACH(dev, &g_devices, link) {
				attach_device(dev);
			}
		}
	}

	pthread_mutex_unlock(&g_lock);

	return mod;
}

/* Detach an input module. Reports stay attached until the device goes away. */
void devi_unregister_hid_client(void *handle)
{
	module_t *mod = (module_t *)handle;

	if (!mod) {
		return;
	}

	pthread_mutex_lock(&g_lock);
	TAILQ_REMOVE(&g_modules, mod, link);
	pthread_mutex_unlock(&g_lock);

	free(mod);
}
