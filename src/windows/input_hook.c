/* libUIOHook: Cross-platform keyboard and mouse hooking from userland.
 * Copyright (C) 2006-2020 Alexander Barker.  All Rights Received.
 * https://github.com/kwhat/libuiohook/
 *
 * libUIOHook is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * libUIOHook is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <inttypes.h>
#include <uiohook.h>
#include <windows.h>
#include <dbt.h>
#include <locale.h>

#include "input_helper.h"
#include "logger.h"

#include <glib.h>

#define DX_SAMPLE_BUFFER_SIZE 512

HWND dllwindow = NULL;
WNDCLASSEX dllwindow_class;
ATOM class_atom;

// This GUID is for all USB serial host PnP drivers, but you can replace it
// with any valid device class guid.
GUID wceusbsh_guid = { 0x25dbce51, 0x6c8f, 0x4a72, 0x8a,0x6d,0xb5,0x4c,0x2b,0x4f,0xc8,0x35 };

// https://doxygen.reactos.org/dd/d8f/rpcdce2_8h.html#acdf2da79129268d1bc2ac3520e963169
static UUID uuid_nil;
guint dinput_device_hash(gconstpointer uuid) {
    BYTE *data = (BYTE*)uuid;
    short c0 = 0, c1 = 0, x, y;
    unsigned int i;

    if (!uuid) data = (BYTE*)(uuid = &uuid_nil);

    for (i=0; i<sizeof(UUID); i++) {
        c0 += data[i];
        c1 += c0;
    }

    x = -c1 % 255;
    if (x < 0) x += 255;

    y = (c1 - c0) % 255;
    if (y < 0) y += 255;

    return (guint)(y*256 + x);
}
guint dword_hash(gconstpointer dword) {
    return (guint)*((DWORD *)dword);
}

guint dinput_device_equal(gconstpointer v1, gconstpointer v2) {
    return dinput_device_hash(v1) == dinput_device_hash(v2);
}
guint dword_hash_equal(gconstpointer v1, gconstpointer v2) {
    return dword_hash(v1) == dword_hash(v2);
}

GHashTable *dinput_devices = NULL; // InputDevice
BOOL dinput_new_devices = TRUE;

typedef struct InputDevice {
    WCHAR *tsz_product_name;
    WCHAR *tsz_instance_name;
    GUID guid_instance;
    GUID guid_product;
    uint16_t vendor_id;
    uint16_t product_id;
    LPDIRECTINPUTDEVICE8 did;
    GHashTable *names; // <DWORD, WCHAR *>
    GHashTable *type_to_ofs; // Map<DWORD, DWORD>
    GHashTable *ofs_to_type; // Map<DWORD, DWORD>
    GHashTable *active_map; // Map<DWORD, void *>
} InputDevice;

InputDevice *input_device_create() {
    InputDevice *input_device = (InputDevice *)calloc(1, sizeof(InputDevice));
    input_device->names = g_hash_table_new(dword_hash, dword_hash_equal);
    input_device->type_to_ofs = g_hash_table_new(dword_hash, dword_hash_equal);
    input_device->ofs_to_type = g_hash_table_new(dword_hash, dword_hash_equal);
    input_device->active_map = g_hash_table_new(dword_hash, dword_hash_equal);
    return input_device;
}

void input_device_destroy(InputDevice *input_device) {
    if (input_device->tsz_product_name != 0) {
        free((void *)input_device->tsz_product_name);
    }
    if (input_device->tsz_instance_name != 0) {
        free((void *)input_device->tsz_instance_name);
    }
    if (input_device->names != NULL) {
        g_hash_table_destroy(input_device->names);
    }
    if (input_device->type_to_ofs != NULL) {
        g_hash_table_destroy(input_device->type_to_ofs);
    }
    if (input_device->ofs_to_type != NULL) {
        g_hash_table_destroy(input_device->ofs_to_type);
    }
    if (input_device->active_map != NULL) {
        g_hash_table_destroy(input_device->active_map);
    }
    free(input_device);
}

LPDIRECTINPUT8 direct_input = NULL;
UINT_PTR tick_timer = 0;
void tick_run();
void handle_tick(
    HWND hWnd,
    UINT msg,
    UINT_PTR nIDEvent,
    DWORD uElapsed
);

// Thread and hook handles.
static DWORD hook_thread_id = 0;
static HHOOK keyboard_event_hhook = NULL, mouse_event_hhook = NULL;
static HWINEVENTHOOK win_event_hhook = NULL;

// The handle to the DLL module pulled in DllMain on DLL_PROCESS_ATTACH.
extern HINSTANCE hInst;

// Modifiers for tracking key masks.
static unsigned short int current_modifiers = 0x0000;

// Click count globals.
static unsigned short click_count = 0;
static DWORD click_time = 0;
static unsigned short int click_button = MOUSE_NOBUTTON;
static POINT last_click;

// Static event memory.
static uiohook_event event;

// Event dispatch callback.
static dispatcher_t dispatcher = NULL;

static unsigned short int grab_mouse_click_event = 0x00;

UIOHOOK_API void hook_set_dispatch_proc(dispatcher_t dispatch_proc) {
    logger(LOG_LEVEL_DEBUG, "%s [%u]: Setting new dispatch callback to %#p.\n",
            __FUNCTION__, __LINE__, dispatch_proc);

    dispatcher = dispatch_proc;
}

// Send out an event if a dispatcher was set.
static inline void dispatch_event(uiohook_event *const event) {
    if (dispatcher != NULL) {
        logger(LOG_LEVEL_DEBUG, "%s [%u]: Dispatching event type %u.\n",
                __FUNCTION__, __LINE__, event->type);

        dispatcher(event);
    } else {
        logger(LOG_LEVEL_WARN, "%s [%u]: No dispatch callback set!\n",
                __FUNCTION__, __LINE__);
    }
}


// Set the native modifier mask for future events.
static inline void set_modifier_mask(unsigned short int mask) {
    current_modifiers |= mask;
}

// Unset the native modifier mask for future events.
static inline void unset_modifier_mask(unsigned short int mask) {
    current_modifiers &= ~mask;
}

// Get the current native modifier mask state.
static inline unsigned short int get_modifiers() {
    return current_modifiers;
}

// Initialize the modifier mask to the current modifiers.
static void initialize_modifiers() {
    current_modifiers = 0x0000;

    // NOTE We are checking the high order bit, so it will be < 0 for a singed short.
    if (GetKeyState(VK_LSHIFT)   < 0) { set_modifier_mask(MASK_SHIFT_L);     }
    if (GetKeyState(VK_RSHIFT)   < 0) { set_modifier_mask(MASK_SHIFT_R);     }
    if (GetKeyState(VK_LCONTROL) < 0) { set_modifier_mask(MASK_CTRL_L);      }
    if (GetKeyState(VK_RCONTROL) < 0) { set_modifier_mask(MASK_CTRL_R);      }
    if (GetKeyState(VK_LMENU)    < 0) { set_modifier_mask(MASK_ALT_L);       }
    if (GetKeyState(VK_RMENU)    < 0) { set_modifier_mask(MASK_ALT_R);       }
    if (GetKeyState(VK_LWIN)     < 0) { set_modifier_mask(MASK_META_L);      }
    if (GetKeyState(VK_RWIN)     < 0) { set_modifier_mask(MASK_META_R);      }

    if (GetKeyState(VK_LBUTTON)  < 0) { set_modifier_mask(MASK_BUTTON1);     }
    if (GetKeyState(VK_RBUTTON)  < 0) { set_modifier_mask(MASK_BUTTON2);     }
    if (GetKeyState(VK_MBUTTON)  < 0) { set_modifier_mask(MASK_BUTTON3);     }
    if (GetKeyState(VK_XBUTTON1) < 0) { set_modifier_mask(MASK_BUTTON4);     }
    if (GetKeyState(VK_XBUTTON2) < 0) { set_modifier_mask(MASK_BUTTON5);     }

    if (GetKeyState(VK_NUMLOCK)  < 0) { set_modifier_mask(MASK_NUM_LOCK);    }
    if (GetKeyState(VK_CAPITAL)  < 0) { set_modifier_mask(MASK_CAPS_LOCK);   }
    if (GetKeyState(VK_SCROLL)   < 0) { set_modifier_mask(MASK_SCROLL_LOCK); }
}


/* Retrieves the mouse wheel scroll type. This function cannot be included as
 * part of the input_helper.h due to platform specific calling restrictions.
 */
static uint8_t get_scroll_wheel_type() {
    uint8_t value;
    UINT wheel_type;

    SystemParametersInfo(SPI_GETWHEELSCROLLLINES, 0, &wheel_type, 0);
    if (wheel_type == WHEEL_PAGESCROLL) {
        value = WHEEL_BLOCK_SCROLL;
    } else {
        value = WHEEL_UNIT_SCROLL;
    }

    return value;
}

/* Retrieves the mouse wheel scroll amount. This function cannot be included as
 * part of the input_helper.h due to platform specific calling restrictions.
 */
static uint16_t get_scroll_wheel_amount() {
    uint16_t value;
    UINT wheel_amount;

    SystemParametersInfo(SPI_GETWHEELSCROLLLINES, 0, &wheel_amount, 0);
    if (wheel_amount == WHEEL_PAGESCROLL) {
        value = 1;
    } else {
        value = (uint16_t) wheel_amount;
    }

    return value;
}

void unregister_running_hooks() {
    // Stop the event hook and any timer still running.
    if (win_event_hhook != NULL) {
        UnhookWinEvent(win_event_hhook);
        win_event_hhook = NULL;
    }

    // Destroy the native hooks.
    if (keyboard_event_hhook != NULL) {
        UnhookWindowsHookEx(keyboard_event_hhook);
        keyboard_event_hhook = NULL;
    }

    if (mouse_event_hhook != NULL) {
        UnhookWindowsHookEx(mouse_event_hhook);
        mouse_event_hhook = NULL;
    }

    if (dinput_devices != NULL) {
        g_hash_table_destroy(dinput_devices);
        dinput_devices = NULL;
    }

    if (dllwindow != NULL) {
        CloseWindow(dllwindow);
    }
}

void hook_start_proc() {
    // Get the local system time in UNIX epoch form.
    uint64_t timestamp = GetMessageTime();

    // Populate the hook start event.
    event.time = timestamp;
    event.reserved = 0x00;

    event.type = EVENT_HOOK_ENABLED;
    event.mask = 0x00;

    // Fire the hook start event.
    dispatch_event(&event);
}

void hook_stop_proc() {
    // Get the local system time in UNIX epoch form.
    uint64_t timestamp = GetMessageTime();

    // Populate the hook stop event.
    event.time = timestamp;
    event.reserved = 0x00;

    event.type = EVENT_HOOK_DISABLED;
    event.mask = 0x00;

    // Fire the hook stop event.
    dispatch_event(&event);
}

static void process_key_pressed(KBDLLHOOKSTRUCT *kbhook) {
    // Check and setup modifiers.
    if      (kbhook->vkCode == VK_LSHIFT)   { set_modifier_mask(MASK_SHIFT_L);     }
    else if (kbhook->vkCode == VK_RSHIFT)   { set_modifier_mask(MASK_SHIFT_R);     }
    else if (kbhook->vkCode == VK_LCONTROL) { set_modifier_mask(MASK_CTRL_L);      }
    else if (kbhook->vkCode == VK_RCONTROL) { set_modifier_mask(MASK_CTRL_R);      }
    else if (kbhook->vkCode == VK_LMENU)    { set_modifier_mask(MASK_ALT_L);       }
    else if (kbhook->vkCode == VK_RMENU)    { set_modifier_mask(MASK_ALT_R);       }
    else if (kbhook->vkCode == VK_LWIN)     { set_modifier_mask(MASK_META_L);      }
    else if (kbhook->vkCode == VK_RWIN)     { set_modifier_mask(MASK_META_R);      }
    else if (kbhook->vkCode == VK_NUMLOCK)  { set_modifier_mask(MASK_NUM_LOCK);    }
    else if (kbhook->vkCode == VK_CAPITAL)  { set_modifier_mask(MASK_CAPS_LOCK);   }
    else if (kbhook->vkCode == VK_SCROLL)   { set_modifier_mask(MASK_SCROLL_LOCK); }

    // Populate key pressed event.
    event.time = kbhook->time;
    event.reserved = 0x00;

    event.type = EVENT_KEY_PRESSED;
    event.mask = get_modifiers();

    event.data.keyboard.keycode = keycode_to_scancode(kbhook->vkCode, kbhook->flags);
    event.data.keyboard.rawcode = (uint16_t) kbhook->vkCode;
    event.data.keyboard.keychar = CHAR_UNDEFINED;

    logger(LOG_LEVEL_DEBUG, "%s [%u]: Key %#X pressed. (%#X)\n",
            __FUNCTION__, __LINE__, event.data.keyboard.keycode, event.data.keyboard.rawcode);

    // Populate key pressed event.
    dispatch_event(&event);

    // If the pressed event was not consumed...
    if (event.reserved ^ 0x01) {
        // Buffer for unicode typed chars. No more than 2 needed.
        WCHAR buffer[2]; // = { WCH_NONE };

        // If the pressed event was not consumed and a unicode char exists...
        SIZE_T count = keycode_to_unicode(kbhook->vkCode, buffer, sizeof(buffer));
        for (unsigned int i = 0; i < count; i++) {
            // Populate key typed event.
            event.time = kbhook->time;
            event.reserved = 0x00;

            event.type = EVENT_KEY_TYPED;
            event.mask = get_modifiers();

            event.data.keyboard.keycode = VC_UNDEFINED;
            event.data.keyboard.rawcode = (uint16_t) kbhook->vkCode;
            event.data.keyboard.keychar = buffer[i];

            logger(LOG_LEVEL_DEBUG, "%s [%u]: Key %#X typed. (%lc)\n",
                    __FUNCTION__, __LINE__, event.data.keyboard.keycode, (wint_t) event.data.keyboard.keychar);

            // Fire key typed event.
            dispatch_event(&event);
        }
    }
}

static void process_key_released(KBDLLHOOKSTRUCT *kbhook) {
    // Check and setup modifiers.
    if      (kbhook->vkCode == VK_LSHIFT)   { unset_modifier_mask(MASK_SHIFT_L);     }
    else if (kbhook->vkCode == VK_RSHIFT)   { unset_modifier_mask(MASK_SHIFT_R);     }
    else if (kbhook->vkCode == VK_LCONTROL) { unset_modifier_mask(MASK_CTRL_L);      }
    else if (kbhook->vkCode == VK_RCONTROL) { unset_modifier_mask(MASK_CTRL_R);      }
    else if (kbhook->vkCode == VK_LMENU)    { unset_modifier_mask(MASK_ALT_L);       }
    else if (kbhook->vkCode == VK_RMENU)    { unset_modifier_mask(MASK_ALT_R);       }
    else if (kbhook->vkCode == VK_LWIN)     { unset_modifier_mask(MASK_META_L);      }
    else if (kbhook->vkCode == VK_RWIN)     { unset_modifier_mask(MASK_META_R);      }
    else if (kbhook->vkCode == VK_NUMLOCK)  { unset_modifier_mask(MASK_NUM_LOCK);    }
    else if (kbhook->vkCode == VK_CAPITAL)  { unset_modifier_mask(MASK_CAPS_LOCK);   }
    else if (kbhook->vkCode == VK_SCROLL)   { unset_modifier_mask(MASK_SCROLL_LOCK); }

    // Populate key pressed event.
    event.time = kbhook->time;
    event.reserved = 0x00;

    event.type = EVENT_KEY_RELEASED;
    event.mask = get_modifiers();

    event.data.keyboard.keycode = keycode_to_scancode(kbhook->vkCode, kbhook->flags);
    event.data.keyboard.rawcode = (uint16_t) kbhook->vkCode;
    event.data.keyboard.keychar = CHAR_UNDEFINED;

    logger(LOG_LEVEL_DEBUG, "%s [%u]: Key %#X released. (%#X)\n",
            __FUNCTION__, __LINE__, event.data.keyboard.keycode, event.data.keyboard.rawcode);

    // Fire key released event.
    dispatch_event(&event);
}

LRESULT CALLBACK keyboard_hook_event_proc(int nCode, WPARAM wParam, LPARAM lParam) {
    KBDLLHOOKSTRUCT *kbhook = (KBDLLHOOKSTRUCT *) lParam;
    switch (wParam) {
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            process_key_pressed(kbhook);
            break;

        case WM_KEYUP:
        case WM_SYSKEYUP:
            process_key_released(kbhook);
            break;

        default:
            // In theory this *should* never execute.
            logger(LOG_LEVEL_DEBUG, "%s [%u]: Unhandled Windows keyboard event: %#X.\n",
                    __FUNCTION__, __LINE__, (unsigned int) wParam);
            break;
    }

    LRESULT hook_result = -1;
    if (nCode < 0 || event.reserved ^ 0x01) {
        hook_result = CallNextHookEx(keyboard_event_hhook, nCode, wParam, lParam);
    } else {
        logger(LOG_LEVEL_DEBUG, "%s [%u]: Consuming the current event. (%li)\n",
                __FUNCTION__, __LINE__, (long) hook_result);
    }

    return hook_result;
}


static void process_button_pressed(MSLLHOOKSTRUCT *mshook, uint16_t button) {
    DWORD timestamp = mshook->time;

    // Track the number of clicks, the button must match the previous button.
    if (button == click_button && (long int) (timestamp - click_time) <= hook_get_multi_click_time()) {
        if (click_count < USHRT_MAX) {
            click_count++;
        } else {
            logger(LOG_LEVEL_WARN, "%s [%u]: Click count overflow detected!\n",
                    __FUNCTION__, __LINE__);
        }
    } else {
        // Reset the click count.
        click_count = 1;

        // Set the previous button.
        click_button = button;
    }

    // Save this events time to calculate the click_count.
    click_time = timestamp;

    // Store the last click point.
    last_click.x = mshook->pt.x;
    last_click.y = mshook->pt.y;

    // Populate mouse pressed event.
    event.time = timestamp;
    event.reserved = grab_mouse_click_event;

    event.type = EVENT_MOUSE_PRESSED;
    event.mask = get_modifiers();

    event.data.mouse.button = button;
    event.data.mouse.clicks = click_count;

    event.data.mouse.x = (int16_t) mshook->pt.x;
    event.data.mouse.y = (int16_t) mshook->pt.y;

    logger(LOG_LEVEL_DEBUG, "%s [%u]: Button %u  pressed %u time(s). (%u, %u)\n",
            __FUNCTION__, __LINE__, event.data.mouse.button, event.data.mouse.clicks,
            event.data.mouse.x, event.data.mouse.y);

    // Fire mouse pressed event.
    dispatch_event(&event);
}

static void process_button_released(MSLLHOOKSTRUCT *mshook, uint16_t button) {
    // Populate mouse released event.
    event.time = mshook->time;
    event.reserved = grab_mouse_click_event;

    event.type = EVENT_MOUSE_RELEASED;
    event.mask = get_modifiers();

    event.data.mouse.button = button;
    event.data.mouse.clicks = click_count;

    event.data.mouse.x = (int16_t) mshook->pt.x;
    event.data.mouse.y = (int16_t) mshook->pt.y;

    logger(LOG_LEVEL_DEBUG, "%s [%u]: Button %u released %u time(s). (%u, %u)\n",
            __FUNCTION__, __LINE__, event.data.mouse.button,
            event.data.mouse.clicks,
            event.data.mouse.x, event.data.mouse.y);

    // Fire mouse released event.
    dispatch_event(&event);

    // If the pressed event was not consumed...
    if ((event.reserved ^ 0x01 || grab_mouse_click_event ^ 0x00) && last_click.x == mshook->pt.x && last_click.y == mshook->pt.y) {
        // Populate mouse clicked event.
        event.time = mshook->time;
        event.reserved = grab_mouse_click_event;

        event.type = EVENT_MOUSE_CLICKED;
        event.mask = get_modifiers();

        event.data.mouse.button = button;
        event.data.mouse.clicks = click_count;
        event.data.mouse.x = (int16_t) mshook->pt.x;
        event.data.mouse.y = (int16_t) mshook->pt.y;

        logger(LOG_LEVEL_DEBUG, "%s [%u]: Button %u clicked %u time(s). (%u, %u)\n",
                __FUNCTION__, __LINE__, event.data.mouse.button, event.data.mouse.clicks,
                event.data.mouse.x, event.data.mouse.y);

        // Fire mouse clicked event.
        dispatch_event(&event);
    }

    // Reset the number of clicks.
    if (button == click_button && (long int) (event.time - click_time) > hook_get_multi_click_time()) {
        // Reset the click count.
        click_count = 0;
    }
}

static void process_mouse_moved(MSLLHOOKSTRUCT *mshook) {
    uint64_t timestamp = mshook->time;

    // We received a mouse move event with the mouse actually moving.
    // This verifies that the mouse was moved after being depressed.
    if (last_click.x != mshook->pt.x || last_click.y != mshook->pt.y) {
        // Reset the click count.
        if (click_count != 0 && (long) (timestamp - click_time) > hook_get_multi_click_time()) {
            click_count = 0;
        }

        // Populate mouse move event.
        event.time = timestamp;
        event.reserved = 0x00;

        event.mask = get_modifiers();

        // Check the modifier mask range for MASK_BUTTON1 - 5.
        bool mouse_dragged = event.mask & (MASK_BUTTON1 | MASK_BUTTON2 | MASK_BUTTON3 | MASK_BUTTON4 | MASK_BUTTON5);
        if (mouse_dragged) {
            // Create Mouse Dragged event.
            event.type = EVENT_MOUSE_DRAGGED;
        } else {
            // Create a Mouse Moved event.
            event.type = EVENT_MOUSE_MOVED;
        }

        event.data.mouse.button = MOUSE_NOBUTTON;
        event.data.mouse.clicks = click_count;
        event.data.mouse.x = (int16_t) mshook->pt.x;
        event.data.mouse.y = (int16_t) mshook->pt.y;

        logger(LOG_LEVEL_DEBUG, "%s [%u]: Mouse %s to %u, %u.\n",
                __FUNCTION__, __LINE__,  mouse_dragged ? "dragged" : "moved",
                event.data.mouse.x, event.data.mouse.y);

        // Fire mouse move event.
        dispatch_event(&event);
    }
}

static void process_mouse_wheel(MSLLHOOKSTRUCT *mshook, uint8_t direction) {
    // Track the number of clicks.
    // Reset the click count and previous button.
    click_count = 1;
    click_button = MOUSE_NOBUTTON;

    // Populate mouse wheel event.
    event.time = mshook->time;
    event.reserved = 0x00;

    event.type = EVENT_MOUSE_WHEEL;
    event.mask = get_modifiers();

    event.data.wheel.clicks = click_count;
    event.data.wheel.x = (int16_t) mshook->pt.x;
    event.data.wheel.y = (int16_t) mshook->pt.y;

    event.data.wheel.type = get_scroll_wheel_type();
    event.data.wheel.amount = get_scroll_wheel_amount();

    /* Delta HIWORD(mshook->mouseData)
     * A positive value indicates that the wheel was rotated
     * forward, away from the user; a negative value indicates that
     * the wheel was rotated backward, toward the user. One wheel
     * click is defined as WHEEL_DELTA, which is 120. */
    event.data.wheel.rotation = ((int16_t) HIWORD(mshook->mouseData) / WHEEL_DELTA) * -1;

    // Set the direction based on what event was received.
    event.data.wheel.direction = direction;

    logger(LOG_LEVEL_DEBUG, "%s [%u]: Mouse wheel type %u, rotated %i units in the %u direction at %u, %u.\n",
            __FUNCTION__, __LINE__, event.data.wheel.type,
            event.data.wheel.amount * event.data.wheel.rotation,
            event.data.wheel.direction,
            event.data.wheel.x, event.data.wheel.y);

    // Fire mouse wheel event.
    dispatch_event(&event);
}

LRESULT CALLBACK mouse_hook_event_proc(int nCode, WPARAM wParam, LPARAM lParam) {
    MSLLHOOKSTRUCT *mshook = (MSLLHOOKSTRUCT *) lParam;
    switch (wParam) {
        case WM_LBUTTONDOWN:
            set_modifier_mask(MASK_BUTTON1);
            process_button_pressed(mshook, MOUSE_BUTTON1);
            break;

        case WM_RBUTTONDOWN:
            set_modifier_mask(MASK_BUTTON2);
            process_button_pressed(mshook, MOUSE_BUTTON2);
            break;

        case WM_MBUTTONDOWN:
            set_modifier_mask(MASK_BUTTON3);
            process_button_pressed(mshook, MOUSE_BUTTON3);
            break;

        case WM_XBUTTONDOWN:
        case WM_NCXBUTTONDOWN:
            if (HIWORD(mshook->mouseData) == XBUTTON1) {
                set_modifier_mask(MASK_BUTTON4);
                process_button_pressed(mshook, MOUSE_BUTTON4);
            } else if (HIWORD(mshook->mouseData) == XBUTTON2) {
                set_modifier_mask(MASK_BUTTON5);
                process_button_pressed(mshook, MOUSE_BUTTON5);
            } else {
                // Extra mouse buttons.
                uint16_t button = HIWORD(mshook->mouseData);

                // Add support for mouse 4 & 5.
                if (button == 4) {
                    set_modifier_mask(MOUSE_BUTTON4);
                } else if (button == 5) {
                    set_modifier_mask(MOUSE_BUTTON5);
                }

                process_button_pressed(mshook, button);
            }
            break;


        case WM_LBUTTONUP:
            unset_modifier_mask(MASK_BUTTON1);
            process_button_released(mshook, MOUSE_BUTTON1);
            break;

        case WM_RBUTTONUP:
            unset_modifier_mask(MASK_BUTTON2);
            process_button_released(mshook, MOUSE_BUTTON2);
            break;

        case WM_MBUTTONUP:
            unset_modifier_mask(MASK_BUTTON3);
            process_button_released(mshook, MOUSE_BUTTON3);
            break;

        case WM_XBUTTONUP:
        case WM_NCXBUTTONUP:
            if (HIWORD(mshook->mouseData) == XBUTTON1) {
                unset_modifier_mask(MASK_BUTTON4);
                process_button_released(mshook, MOUSE_BUTTON4);
            } else if (HIWORD(mshook->mouseData) == XBUTTON2) {
                unset_modifier_mask(MASK_BUTTON5);
                process_button_released(mshook, MOUSE_BUTTON5);
            } else {
                // Extra mouse buttons.
                uint16_t button = HIWORD(mshook->mouseData);

                // Add support for mouse 4 & 5.
                if (button == 4) {
                    unset_modifier_mask(MOUSE_BUTTON4);
                } else if (button == 5) {
                    unset_modifier_mask(MOUSE_BUTTON5);
                }

                process_button_released(mshook, MOUSE_BUTTON5);
            }
            break;

        case WM_MOUSEMOVE:
            process_mouse_moved(mshook);
            break;

        case WM_MOUSEWHEEL:
            process_mouse_wheel(mshook, WHEEL_VERTICAL_DIRECTION);
            break;

        /* For horizontal scroll wheel support.
         * NOTE Windows >= Vista
         * case 0x020E:
         */
        case WM_MOUSEHWHEEL:
            process_mouse_wheel(mshook, WHEEL_HORIZONTAL_DIRECTION);
            break;

        default:
            // In theory this *should* never execute.
            logger(LOG_LEVEL_DEBUG, "%s [%u]: Unhandled Windows mouse event: %#X.\n",
                    __FUNCTION__, __LINE__, (unsigned int) wParam);
            break;
    }

    LRESULT hook_result = -1;
    if (nCode < 0 || event.reserved ^ 0x01) {
        hook_result = CallNextHookEx(mouse_event_hhook, nCode, wParam, lParam);
    } else {
        logger(LOG_LEVEL_DEBUG, "%s [%u]: Consuming the current event. (%li)\n",
                __FUNCTION__, __LINE__, (long) hook_result);
    }

    return hook_result;
}


// Callback function that handles events.
void CALLBACK win_hook_event_proc(HWINEVENTHOOK hook, DWORD event, HWND hWnd, LONG idObject, LONG idChild, DWORD dwEventThread, DWORD dwmsEventTime) {
    switch (event) {
        case EVENT_OBJECT_NAMECHANGE:
            // logger(LOG_LEVEL_INFO, "%s [%u]: Restarting Windows input hook on window event: %#X.\n",
            //         __FUNCTION__, __LINE__, event);

            // // Remove any keyboard or mouse hooks that are still running.
            // if (keyboard_event_hhook != NULL) {
            //     UnhookWindowsHookEx(keyboard_event_hhook);
            // }

            // if (mouse_event_hhook != NULL) {
            //     UnhookWindowsHookEx(mouse_event_hhook);
            // }

            // // Restart the event hooks.
            // keyboard_event_hhook = SetWindowsHookEx(WH_KEYBOARD_LL, keyboard_hook_event_proc, hInst, 0);
            // mouse_event_hhook = SetWindowsHookEx(WH_MOUSE_LL, mouse_hook_event_proc, hInst, 0);

            // // Re-initialize modifier masks.
            // initialize_modifiers();

            // // FIXME We should compare the modifier mask before and after the restart
            // // to determine if we should synthesize missing events.

            // // Check for event hook error.
            // if (keyboard_event_hhook == NULL || mouse_event_hhook == NULL) {
            //     logger(LOG_LEVEL_ERROR, "%s [%u]: SetWindowsHookEx() failed! (%#lX)\n",
            //             __FUNCTION__, __LINE__, (unsigned long) GetLastError());
            // }
            break;

        default:
            logger(LOG_LEVEL_DEBUG, "%s [%u]: Unhandled Windows window event: %#X.\n",
                    __FUNCTION__, __LINE__, event);
    }
}

UIOHOOK_API void grab_mouse_click(bool enabled) {
    if (enabled) {
        grab_mouse_click_event = 0x01;
    } else {
        grab_mouse_click_event = 0x00;
    }
}

UIOHOOK_API int hook_run() {
    if (DirectInput8Create(GetModuleHandle(NULL), DIRECTINPUT_VERSION, &IID_IDirectInput8, (void**)&direct_input, NULL) != 0) {
        logger(LOG_LEVEL_WARN, "%s [%u]: Failed to create DirectInput8.\n",
                __FUNCTION__, __LINE__);
    }

    int status = UIOHOOK_FAILURE;

    // Set the thread id we want to signal later.
    hook_thread_id = GetCurrentThreadId();

    // Spot check the hInst in case the library was statically linked and DllMain
    // did not receive a pointer on load.
    if (hInst == NULL) {
        logger(LOG_LEVEL_WARN, "%s [%u]: hInst was not set by DllMain().\n",
                __FUNCTION__, __LINE__);

        hInst = GetModuleHandle(NULL);
        if (hInst != NULL) {
            // Initialize native input helper functions.
            load_input_helper();
        } else {
            logger(LOG_LEVEL_ERROR, "%s [%u]: Could not determine hInst for SetWindowsHookEx()! (%#lX)\n",
                    __FUNCTION__, __LINE__, (unsigned long) GetLastError());

            status = UIOHOOK_ERROR_GET_MODULE_HANDLE;
        }
    }

    // Create the native hooks.
    keyboard_event_hhook = SetWindowsHookEx(WH_KEYBOARD_LL, keyboard_hook_event_proc, hInst, 0);
    mouse_event_hhook = SetWindowsHookEx(WH_MOUSE_LL, mouse_hook_event_proc, hInst, 0);

    // Create a window event hook to listen for capture change.
    win_event_hhook = SetWinEventHook(
            EVENT_OBJECT_NAMECHANGE, EVENT_OBJECT_NAMECHANGE,
            NULL,
            win_hook_event_proc,
            0, 0,
            WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

    // If we did not encounter a problem, start processing events.
    if (keyboard_event_hhook != NULL && mouse_event_hhook != NULL) {
        if (win_event_hhook == NULL) {
            logger(LOG_LEVEL_WARN, "%s [%u]: SetWinEventHook() failed!\n",
                    __FUNCTION__, __LINE__);
        }

        logger(LOG_LEVEL_DEBUG, "%s [%u]: SetWindowsHookEx() successful.\n",
                __FUNCTION__, __LINE__);

        // Check and setup modifiers.
        initialize_modifiers();

        // Set the exit status.
        status = UIOHOOK_SUCCESS;

        // Windows does not have a hook start event or callback so we need to
        // manually fake it.
        hook_start_proc();

        tick_run();

        // Block until the thread receives an WM_QUIT request.
        MSG message;
        while (GetMessage(&message, (HWND)NULL, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessage(&message);
        }
    } else {
        logger(LOG_LEVEL_ERROR, "%s [%u]: SetWindowsHookEx() failed! (%#lX)\n",
                __FUNCTION__, __LINE__, (unsigned long) GetLastError());

        status = UIOHOOK_ERROR_SET_WINDOWS_HOOK_EX;
    }


    // Unregister any hooks that may still be installed.
    unregister_running_hooks();

    // We must explicitly call the cleanup handler because Windows does not
    // provide a thread cleanup method like POSIX pthread_cleanup_push/pop.
    hook_stop_proc();

    return status;
}

BOOL DoRegisterDeviceInterfaceToHwnd(
    IN GUID InterfaceClassGuid,
    IN HWND hWnd,
    OUT HDEVNOTIFY* hDeviceNotify
) {
    DEV_BROADCAST_DEVICEINTERFACE NotificationFilter;

    ZeroMemory(&NotificationFilter, sizeof(NotificationFilter));
    NotificationFilter.dbcc_size = sizeof(DEV_BROADCAST_DEVICEINTERFACE);
    NotificationFilter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    NotificationFilter.dbcc_classguid = InterfaceClassGuid;

    *hDeviceNotify = RegisterDeviceNotification(
        hWnd,                       // events recipient
        &NotificationFilter,        // type of device
        DEVICE_NOTIFY_ALL_INTERFACE_CLASSES | DEVICE_NOTIFY_WINDOW_HANDLE // type of recipient handle
    );

    if (NULL == *hDeviceNotify)
    {
        // ErrorHandler(L"RegisterDeviceNotification");
        return FALSE;
    }

    return TRUE;
}

LRESULT CALLBACK handle_window_proc(
  _In_ HWND   hWnd,
  _In_ UINT   uMsg,
  _In_ WPARAM wParam,
  _In_ LPARAM lParam
) {
    logger(LOG_LEVEL_DEBUG, "%s [%u]: WindowProc\n",
            __FUNCTION__, __LINE__);
    static HDEVNOTIFY hDeviceNotify;

    switch (uMsg)
    {
        case WM_CREATE:
            //
            // This is the actual registration., In this example, registration
            // should happen only once, at application startup when the window
            // is created.
            //
            // If you were using a service, you would put this in your main code
            // path as part of your service initialization.
            //
            if (!DoRegisterDeviceInterfaceToHwnd(
                wceusbsh_guid,
                hWnd,
                &hDeviceNotify))
            {
                // Terminate on failure.
                // ErrorHandler(L"DoRegisterDeviceInterfaceToHwnd");
                ExitProcess(1);
            }
        case WM_DEVICECHANGE:
            logger(LOG_LEVEL_DEBUG, "%s [%u]: WM_DEVICECHANGE\n",
                    __FUNCTION__, __LINE__);
            switch (wParam)
            {
                case DBT_DEVNODES_CHANGED:
                    dinput_new_devices = TRUE;
                    break;
                default:
                    break;
            }
            return DefWindowProc(hWnd, uMsg, wParam, lParam);
        case WM_DESTROY:
            PostQuitMessage(0);
            break;
        default:
            return DefWindowProc(hWnd, uMsg, wParam, lParam);
   }
   return 0;
}

UIOHOOK_API int hook_stop() {
    int status = UIOHOOK_FAILURE;

    // Try to exit the thread naturally.
    if (PostThreadMessage(hook_thread_id, WM_QUIT, (WPARAM) NULL, (LPARAM) NULL)) {
        status = UIOHOOK_SUCCESS;
    }

    logger(LOG_LEVEL_DEBUG, "%s [%u]: Status: %#X.\n",
            __FUNCTION__, __LINE__, status);

    return status;
}

BOOL CALLBACK enum_devices_objects_cb(LPCDIDEVICEOBJECTINSTANCE lpddoi, LPVOID pvRef) {
    InputDevice *input_device = (InputDevice *)pvRef;

    CHAR *name = (CHAR *)calloc(
        strlen(&lpddoi->tszName[0]) + 1,
        sizeof(CHAR)
    );
    strcpy(name, (CHAR *)lpddoi->tszName);

    DWORD *dw_type = calloc(1, sizeof(DWORD));
    *dw_type = lpddoi->dwType;
    g_hash_table_insert(input_device->names, (gpointer)dw_type, (gpointer)name);

    // logger(LOG_LEVEL_DEBUG, "%s [%u]: Added object #%u: type: %lu/%lu, name: %s.\n",
    //         __FUNCTION__, __LINE__,
    //         dinput_device_hash(&input_device->guid_instance),
    //         *dw_type,
    //         lpddoi->dwType,
    //         name);

    // if (g.s.bDirectInputVerboseLogging) {
    // 	qWarning("GlobalShortcutWin: EnumObjects: device %s %s object 0x%.8lx %s",
    // 			 qPrintable(QUuid(id->guid).toString()), qPrintable(id->name),
    // 			 static_cast< unsigned long >(lpddoi->dwType), qPrintable(name));
    // }

    return DIENUM_CONTINUE;
}

BOOL enum_devices_cb(LPCDIDEVICEINSTANCE pdidi, LPVOID pContext) {
    if (g_hash_table_contains(dinput_devices, (gconstpointer)&pdidi->guidInstance)) {
        logger(LOG_LEVEL_DEBUG, "%s [%u]: Duplicate device #%u: %s.\n",
            __FUNCTION__, __LINE__,
            dinput_device_hash(&pdidi->guidInstance),
            pdidi->tszProductName);
        return DIENUM_CONTINUE;
    } else if (IsEqualGUID(&pdidi->guidInstance, &GUID_SysKeyboard) || IsEqualGUID(&pdidi->guidInstance, &GUID_SysMouse)) {
        logger(LOG_LEVEL_DEBUG, "%s [%u]: Skipping mouse/keyboard #%u: %s.\n",
            __FUNCTION__, __LINE__,
            dinput_device_hash(&pdidi->guidInstance),
            pdidi->tszProductName);
        return DIENUM_CONTINUE;
    }

    HRESULT hr;
    InputDevice *input_device = input_device_create();
    input_device->did = NULL;

    input_device->guid_instance = pdidi->guidInstance;
    input_device->guid_product = pdidi->guidProduct;

    // tszProductName
    input_device->tsz_product_name = (WCHAR *)calloc(wcslen((WCHAR *)pdidi->tszProductName)+1, sizeof(WCHAR));
    wcscpy(input_device->tsz_product_name, (WCHAR *)pdidi->tszProductName);
    // // tszInstanceName
    // input_device->tsz_instance_name = (WCHAR *)calloc(wcslen((WCHAR *)pdidi->tszIntanceName)+1, sizeof(WCHAR));
    // wcscpy(input_device->tsz_instance_name, (WCHAR *)pdidi->tszIntanceName);

    BYTE pidvid[8] = { 0, 0, 'P', 'I', 'D', 'V', 'I', 'D' };
    if (memcmp(input_device->guid_product.Data4, pidvid, 8) == 0) {
        uint16_t vendor_id  = input_device->guid_product.Data1 & 0xffff;
        uint16_t product_id = (input_device->guid_product.Data1 >> 16) & 0xffff;

        input_device->vendor_id  = vendor_id;
        input_device->product_id = product_id;
    } else {
        input_device->vendor_id  = 0x00;
        input_device->product_id = 0x00;
    }

    {
        if (input_device->vendor_id == 0x262A) {
            logger(LOG_LEVEL_DEBUG, "%s [%u]: Rejected blacklisted device\n",
                    __FUNCTION__, __LINE__);
            input_device_destroy(input_device);
            return DIENUM_CONTINUE;
        }
    }

    if (IDirectInput_CreateDevice(direct_input, &pdidi->guidInstance, &input_device->did, NULL) < 0) {
        logger(LOG_LEVEL_DEBUG, "%s [%u]: Failed to create device\n",
                __FUNCTION__, __LINE__);
        input_device_destroy(input_device);
        return DIENUM_CONTINUE;
    }

    if (IDirectInputDevice8_EnumObjects(input_device->did, enum_devices_objects_cb, (void *)input_device, DIDFT_BUTTON) < 0) {
        logger(LOG_LEVEL_DEBUG, "%s [%u]: Failed to enum objects\n",
                __FUNCTION__, __LINE__);
        input_device_destroy(input_device);
        return DIENUM_CONTINUE;
    }

    if (g_hash_table_size(input_device->names)) {
        guint types_len = 0;
        gpointer *types = g_hash_table_get_keys_as_array(input_device->names, &types_len);

        DIOBJECTDATAFORMAT *rgodf = calloc((size_t)types_len, sizeof(DIOBJECTDATAFORMAT));//(size_t)types_len
        DIDATAFORMAT df;
        ZeroMemory(&df, sizeof(df));
        df.dwSize     = sizeof(df);
        df.dwObjSize  = sizeof(DIOBJECTDATAFORMAT);
        df.dwFlags    = DIDF_ABSAXIS;
        df.dwDataSize = (types_len + 3) & (~0x3);
        df.dwNumObjs  = types_len;
        df.rgodf      = rgodf;
        for (guint i = 0; i < types_len; i++) {
            ZeroMemory(&rgodf[i], sizeof(DIOBJECTDATAFORMAT));
            DWORD *dw_type      = calloc(1, sizeof(DWORD));
            *dw_type            = *(DWORD *)types[i];
            DWORD *dw_ofs       = calloc(1, sizeof(DWORD));
            *dw_ofs             = i;
            rgodf[i].dwOfs      = *dw_ofs;
            rgodf[i].dwType     = *dw_type;
            // logger(LOG_LEVEL_DEBUG, "%s [%u]: SetDataFormat: i: %lu; type: %lu/%lu\n",
            //         __FUNCTION__, __LINE__, *dw_ofs, *(DWORD *)types[i]);

            g_hash_table_insert(input_device->ofs_to_type, dw_ofs, dw_type);
            g_hash_table_insert(input_device->type_to_ofs, dw_type, dw_ofs);
        }

        if (IDirectInputDevice8_SetCooperativeLevel(input_device->did, dllwindow, DISCL_NONEXCLUSIVE | DISCL_BACKGROUND) < 0) {
            logger(LOG_LEVEL_DEBUG, "%s [%u]: SetCooperativeLevel failed\n",
                    __FUNCTION__, __LINE__);
        }

        if ((hr = IDirectInputDevice8_SetDataFormat(input_device->did, &df)) < 0) {
            logger(LOG_LEVEL_DEBUG, "%s [%u]: SetDataFormat failed: 0x%.8X; types_len: %u\n",
                    __FUNCTION__, __LINE__, hr, types_len);
        }

        DIPROPDWORD dipdw;

        dipdw.diph.dwSize       = sizeof(DIPROPDWORD);
        dipdw.diph.dwHeaderSize = sizeof(DIPROPHEADER);
        dipdw.diph.dwObj        = 0;
        dipdw.diph.dwHow        = DIPH_DEVICE;
        dipdw.dwData            = DX_SAMPLE_BUFFER_SIZE;

        if (IDirectInputDevice_SetProperty(input_device->did, DIPROP_BUFFERSIZE, &dipdw.diph) < 0) {
            logger(LOG_LEVEL_DEBUG, "%s [%u]: SetProperty failed\n",
                    __FUNCTION__, __LINE__);
        }

        g_hash_table_insert(dinput_devices, (gpointer)&input_device->guid_instance, input_device);
    } else {
        input_device_destroy(input_device);
        return DIENUM_CONTINUE;
    }


    // logger(LOG_LEVEL_DEBUG, "%s [%u]: Enum device #%u: %s.\n",
    //         __FUNCTION__, __LINE__,
    //         dinput_device_hash(&pdidi->guidInstance),
    //         input_device->tsz_product_name);

    return DIENUM_CONTINUE;
}

void handle_dinput_device_button(InputDevice *input_device, DIDEVICEOBJECTDATA data) {
    // logger(LOG_LEVEL_DEBUG, "%s [%u]: Button press change: ofs: %lu\n",
    //         __FUNCTION__, __LINE__, data.dwOfs);

    bool down = data.dwData & 0x80;

    DWORD *type = (DWORD *)g_hash_table_lookup(input_device->ofs_to_type, &data.dwOfs);
    // logger(LOG_LEVEL_DEBUG, "%s [%u]: Button press change: type: %lu\n",
    //         __FUNCTION__, __LINE__, type);
    CHAR *name = (CHAR *)g_hash_table_lookup(input_device->names, type);
    // logger(LOG_LEVEL_DEBUG, "%s [%u]: Button press change: name: %s\n",
    //         __FUNCTION__, __LINE__, name);

    logger(LOG_LEVEL_DEBUG, "%s [%u]: %s: %s Button: %s. (DWORD = %lu)\n",
            __FUNCTION__, __LINE__,
            input_device->tsz_product_name,
            name,
            down ? "down" : "up",
            data.dwOfs);

    // Populate mouse wheel event.
    // event.time = mshook->time;
    event.reserved = 0x00;

    event.type = down ? EVENT_DEVICE_PRESSED : EVENT_DEVICE_RELEASED;
    event.mask = get_modifiers();

    // char *butt_str = calloc(1, str)

    setlocale(LC_ALL, ".UTF8");

    // wchar_t *test = L"Testerino";
    // int size = WideCharToMultiByte(CP_UTF8, 0, test, sizeof(test) + 1, NULL, 0, NULL, NULL);
    // char *button_str = calloc(1, size);
    // WideCharToMultiByte(CP_UTF8, 0, test, sizeof(test) + 1, button_str, size, NULL, NULL);

    // int size = WideCharToMultiByte(CP_UTF8, 0, name, sizeof(name) + 1, NULL, 0, NULL, NULL);
    // char *button_str = calloc(1, size);
    // WideCharToMultiByte(CP_UTF8, 0, name, sizeof(name) + 1, button_str, size, NULL, NULL);

    event.data.device.button = name;

    // Fire mouse wheel event.
    dispatch_event(&event);
}

gboolean dinput_devices_iter(
    gpointer key,
    gpointer value,
    gpointer user_data
) {
    InputDevice *input_device = (InputDevice *)value;
    // logger(LOG_LEVEL_DEBUG, "%s [%u]: Iter device #%u: %s.\n",
    //         __FUNCTION__, __LINE__,
    //         *(guint*)key,
    //         input_device->tszProductName);
    DIDEVICEOBJECTDATA rgdod[DX_SAMPLE_BUFFER_SIZE];
    DWORD items = DX_SAMPLE_BUFFER_SIZE;
    HRESULT hr;

    hr = IDirectInputDevice8_Acquire(input_device->did);

    switch (hr) {
        case DI_OK:
        case S_FALSE:
            break;
        case DIERR_UNPLUGGED:
        case DIERR_GENERIC:
            IDirectInputDevice8_Release(input_device->did);
            free(key);
            input_device_destroy(input_device);
            return true;
        case DIERR_OTHERAPPHASPRIO:
            return false;
        default:
            break;
    }

    {
        // QElapsedTimer timer;
        // timer.start();

        IDirectInputDevice8_Poll(input_device->did);

        // If a call to Poll takes more than
        // a second, warn the user that they
        // might have a misbehaving device.
        // if (timer.elapsed() > 1000) {
        //     qWarning("GlobalShortcut_win: Poll() for device %s took %li msec. This is abnormal, the device is "
        //                 "possibly misbehaving...",
        //                 qPrintable(QUuid(id->guid).toString()), static_cast< long >(timer.elapsed()));
        // }
    }

    hr = IDirectInputDevice8_GetDeviceData(input_device->did, sizeof(DIDEVICEOBJECTDATA), rgdod, &items, 0);
    if (hr < 0) {
        logger(LOG_LEVEL_DEBUG, "%s [%u]: Failed to GetDeviceData: 0x%.8X\n",
                __FUNCTION__, __LINE__, hr);
        return false;
    }

    if (items <= 0)
        return false;

    for (DWORD j = 0; j < items; j++) {
        handle_dinput_device_button(input_device, rgdod[j]);
    }

    return false;
}

void tick_run() {
    // logger(LOG_LEVEL_DEBUG, "%s [%u]: TICKED!!!\n",
    //         __FUNCTION__, __LINE__);

    if (!tick_timer) {
        tick_timer = SetTimer((HWND) NULL, 0, 20, handle_tick);
        dinput_devices = g_hash_table_new(dinput_device_hash, dinput_device_equal);

        dllwindow_class.cbSize = sizeof(dllwindow_class);
        dllwindow_class.style = 0;
        dllwindow_class.lpfnWndProc = handle_window_proc;
        dllwindow_class.cbClsExtra = 0;
        dllwindow_class.cbWndExtra = DLGWINDOWEXTRA;
        dllwindow_class.hInstance = hInst;
        dllwindow_class.hIcon = NULL;
        dllwindow_class.hCursor = NULL;
        dllwindow_class.hbrBackground = NULL;
        dllwindow_class.lpszMenuName = NULL;
        dllwindow_class.lpszClassName = (LPCSTR)L"dllwindow";
        dllwindow_class.hIconSm = NULL;
        class_atom = RegisterClassEx(&dllwindow_class);

        if (!class_atom) {
            logger(LOG_LEVEL_DEBUG, "%s [%u]: Failed to RegisterClassEx\n",
                __FUNCTION__, __LINE__);
        } else {
            dllwindow = CreateWindowEx(0,
                    (LPCSTR)L"mydllwindow",
                    (LPCSTR)L"mydllwindow",
                    WS_OVERLAPPED, 0, 0, 0, 0,
                    HWND_MESSAGE, NULL,
                    hInst, NULL);
        }
    }

    if (dinput_new_devices) {
        IDirectInput_EnumDevices(direct_input, DI8DEVCLASS_ALL, enum_devices_cb, 0, DIEDFL_ATTACHEDONLY);
        dinput_new_devices = FALSE;
    }

    g_hash_table_foreach_steal(
        dinput_devices,
        dinput_devices_iter,
        NULL);
}

void handle_tick(
    HWND hWnd,
    UINT msg,
    UINT_PTR nIDEvent,
    DWORD uElapsed
) {
    tick_run();
}
