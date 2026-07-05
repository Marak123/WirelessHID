from __future__ import annotations


CTRL_VK = 0x11
SHIFT_VK = 0x10
ALT_VK = 0x12

VK_LSHIFT = 0xA0
VK_RSHIFT = 0xA1
VK_LCONTROL = 0xA2
VK_RCONTROL = 0xA3
VK_LMENU = 0xA4
VK_RMENU = 0xA5
VK_LWIN = 0x5B
VK_RWIN = 0x5C

WH_FLAG_EXTENDED = 0x0001

HID_MOD_LCTRL = 0x01
HID_MOD_LSHIFT = 0x02
HID_MOD_LALT = 0x04
HID_MOD_LGUI = 0x08
HID_MOD_RCTRL = 0x10
HID_MOD_RSHIFT = 0x20
HID_MOD_RALT = 0x40
HID_MOD_RGUI = 0x80


VK_TO_HID = {
    0x08: 0x2A,  # Backspace
    0x09: 0x2B,  # Tab
    0x0D: 0x28,  # Enter
    0x13: 0x48,  # Pause
    0x14: 0x39,  # Caps Lock
    0x1B: 0x29,  # Escape
    0x20: 0x2C,  # Space
    0x21: 0x4B,  # Page Up
    0x22: 0x4E,  # Page Down
    0x23: 0x4D,  # End
    0x24: 0x4A,  # Home
    0x25: 0x50,  # Left
    0x26: 0x52,  # Up
    0x27: 0x4F,  # Right
    0x28: 0x51,  # Down
    0x2C: 0x46,  # Print Screen
    0x2D: 0x49,  # Insert
    0x2E: 0x4C,  # Delete
    0x5D: 0x65,  # Application
    0x6A: 0x55,  # Numpad *
    0x6B: 0x57,  # Numpad +
    0x6D: 0x56,  # Numpad -
    0x6E: 0x63,  # Numpad .
    0x6F: 0x54,  # Numpad /
    0x90: 0x53,  # Num Lock
    0x91: 0x47,  # Scroll Lock
    0xBA: 0x33,  # ;
    0xBB: 0x2E,  # =
    0xBC: 0x36,  # ,
    0xBD: 0x2D,  # -
    0xBE: 0x37,  # .
    0xBF: 0x38,  # /
    0xC0: 0x35,  # `
    0xDB: 0x2F,  # [
    0xDC: 0x31,  # \
    0xDD: 0x30,  # ]
    0xDE: 0x34,  # '
}


def vk_to_hid(vk: int, scan_code: int, flags: int) -> tuple[int, int]:
    modifier = _modifier_mask_for_vk(vk, scan_code, flags)
    if modifier:
        return 0, modifier

    if 0x41 <= vk <= 0x5A:
        return 0x04 + (vk - 0x41), 0

    if 0x30 <= vk <= 0x39:
        return (0x27 if vk == 0x30 else 0x1E + (vk - 0x31)), 0

    if 0x60 <= vk <= 0x69:
        return 0x59 + (vk - 0x60), 0

    if 0x70 <= vk <= 0x7B:
        return 0x3A + (vk - 0x70), 0

    return VK_TO_HID.get(vk, 0), 0


def _modifier_mask_for_vk(vk: int, scan_code: int, flags: int) -> int:
    if vk in {VK_LCONTROL, VK_RCONTROL, CTRL_VK}:
        return HID_MOD_RCTRL if vk == VK_RCONTROL or (vk == CTRL_VK and flags & WH_FLAG_EXTENDED) else HID_MOD_LCTRL
    if vk in {VK_LMENU, VK_RMENU, ALT_VK}:
        return HID_MOD_RALT if vk == VK_RMENU or (vk == ALT_VK and flags & WH_FLAG_EXTENDED) else HID_MOD_LALT
    if vk in {VK_LSHIFT, VK_RSHIFT, SHIFT_VK}:
        return HID_MOD_RSHIFT if vk == VK_RSHIFT or (vk == SHIFT_VK and scan_code == 0x36) else HID_MOD_LSHIFT
    if vk == VK_LWIN:
        return HID_MOD_LGUI
    if vk == VK_RWIN:
        return HID_MOD_RGUI
    return 0
