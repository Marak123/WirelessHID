#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>

#include <stdint.h>
#include <wchar.h>

#define WIREHID_QUEUE_CAPACITY 8192
#define WIREHID_ERROR_CAPACITY 512

#define WIREHID_EXPORT __declspec(dllexport)

enum WireHidEventType {
    WH_EVT_KEY_DOWN = 1,
    WH_EVT_KEY_UP = 2,
    WH_EVT_MOUSE_MOVE = 3,
    WH_EVT_MOUSE_BUTTON_DOWN = 4,
    WH_EVT_MOUSE_BUTTON_UP = 5,
    WH_EVT_MOUSE_WHEEL = 6,
    WH_EVT_HOOK_STARTED = 100,
    WH_EVT_HOOK_STOPPED = 101,
    WH_EVT_CAPTURE_ENTER = 102,
    WH_EVT_CAPTURE_LEAVE = 103,
};

enum WireHidEventFlags {
    WH_FLAG_EXTENDED = 0x0001,
    WH_FLAG_INJECTED = 0x0002,
    WH_FLAG_ALTDOWN = 0x0004,
    WH_FLAG_MOUSE_INSIDE = 0x0008,
    WH_FLAG_LEFT_BUTTON = 0x0100,
    WH_FLAG_RIGHT_BUTTON = 0x0200,
    WH_FLAG_MIDDLE_BUTTON = 0x0400,
    WH_FLAG_X1_BUTTON = 0x0800,
    WH_FLAG_X2_BUTTON = 0x1000,
};

typedef struct WireHidEvent {
    uint32_t type;
    uint32_t flags;
    uint32_t timestamp_ms;
    int32_t x;
    int32_t y;
    int32_t data;
    uint32_t vk_code;
    uint32_t scan_code;
} WireHidEvent;

WIREHID_EXPORT int wirehid_start(void);
WIREHID_EXPORT void wirehid_stop(void);
WIREHID_EXPORT int wirehid_is_running(void);
WIREHID_EXPORT void wirehid_set_remote_active(int active);
WIREHID_EXPORT void wirehid_set_keyboard_capture(int enabled);
WIREHID_EXPORT void wirehid_set_mouse_capture(int enabled);
WIREHID_EXPORT void wirehid_set_swallow_keyboard(int enabled);
WIREHID_EXPORT void wirehid_set_swallow_mouse_buttons(int enabled);
WIREHID_EXPORT void wirehid_set_swallow_input(int enabled);
WIREHID_EXPORT void wirehid_set_capture_rect(int left, int top, int right, int bottom);
WIREHID_EXPORT int wirehid_poll_events(WireHidEvent* buffer, int capacity);
WIREHID_EXPORT int wirehid_get_queue_depth(void);
WIREHID_EXPORT int wirehid_get_last_error(wchar_t* buffer, int capacity);

static INIT_ONCE g_init_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_queue_lock;
static CRITICAL_SECTION g_error_lock;
static CRITICAL_SECTION g_state_lock;

static WireHidEvent g_event_queue[WIREHID_QUEUE_CAPACITY];
static size_t g_queue_head = 0;
static size_t g_queue_count = 0;

static wchar_t g_last_error[WIREHID_ERROR_CAPACITY];

static RECT g_capture_rect = {0, 0, 0, 0};
static int g_has_capture_rect = 0;

static volatile LONG g_mouse_inside = 0;
static volatile LONG g_running = 0;
static volatile LONG g_stop_requested = 0;
static volatile LONG g_remote_active = 0;
static volatile LONG g_keyboard_capture = 1;
static volatile LONG g_mouse_capture = 1;
static volatile LONG g_swallow_keyboard = 1;
static volatile LONG g_swallow_mouse_buttons = 1;
static volatile LONG g_ctrl_down = 0;
static volatile LONG g_alt_down = 0;

static HANDLE g_hook_thread = NULL;
static DWORD g_hook_thread_id = 0;
static HHOOK g_keyboard_hook = NULL;
static HHOOK g_mouse_hook = NULL;

static BOOL CALLBACK init_once_callback(PINIT_ONCE init_once, PVOID parameter, PVOID* context) {
    (void)init_once;
    (void)parameter;
    (void)context;

    InitializeCriticalSection(&g_queue_lock);
    InitializeCriticalSection(&g_error_lock);
    InitializeCriticalSection(&g_state_lock);
    return TRUE;
}

static void ensure_initialized(void) {
    InitOnceExecuteOnce(&g_init_once, init_once_callback, NULL, NULL);
}

static int atomic_load_bool(volatile LONG* value) {
    return InterlockedCompareExchange(value, 0, 0) != 0;
}

static void atomic_store_bool(volatile LONG* value, int enabled) {
    InterlockedExchange(value, enabled ? 1 : 0);
}

static void set_last_error_message(const wchar_t* value) {
    ensure_initialized();
    EnterCriticalSection(&g_error_lock);
    if (value == NULL) {
        g_last_error[0] = L'\0';
    } else {
        wcsncpy(g_last_error, value, WIREHID_ERROR_CAPACITY - 1);
        g_last_error[WIREHID_ERROR_CAPACITY - 1] = L'\0';
    }
    LeaveCriticalSection(&g_error_lock);
}

static void clear_last_error_message(void) {
    set_last_error_message(L"");
}

static void push_event(const WireHidEvent* event) {
    if (event == NULL) {
        return;
    }

    ensure_initialized();
    EnterCriticalSection(&g_queue_lock);

    if (event->type == WH_EVT_MOUSE_MOVE && g_queue_count > 0) {
        const size_t last_index = (g_queue_head + g_queue_count - 1) % WIREHID_QUEUE_CAPACITY;
        if (g_event_queue[last_index].type == WH_EVT_MOUSE_MOVE) {
            g_event_queue[last_index] = *event;
            LeaveCriticalSection(&g_queue_lock);
            return;
        }
    }

    if (g_queue_count >= WIREHID_QUEUE_CAPACITY) {
        g_queue_head = (g_queue_head + 1) % WIREHID_QUEUE_CAPACITY;
        g_queue_count--;
    }

    const size_t write_index = (g_queue_head + g_queue_count) % WIREHID_QUEUE_CAPACITY;
    g_event_queue[write_index] = *event;
    g_queue_count++;

    LeaveCriticalSection(&g_queue_lock);
}

static HMODULE get_current_module(void) {
    HMODULE module = NULL;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            (LPCWSTR)(void*)&get_current_module,
            &module)) {
        return NULL;
    }
    return module;
}

static int point_inside_capture_rect(const POINT* point) {
    RECT rect;
    int has_rect = 0;

    ensure_initialized();
    EnterCriticalSection(&g_state_lock);
    rect = g_capture_rect;
    has_rect = g_has_capture_rect;
    LeaveCriticalSection(&g_state_lock);

    if (!has_rect) {
        return 1;
    }

    return point->x >= rect.left && point->x < rect.right && point->y >= rect.top && point->y < rect.bottom;
}

static void update_mouse_inside_state(int inside, DWORD timestamp_ms, POINT point) {
    const LONG next = inside ? 1 : 0;
    const LONG previous = InterlockedExchange(&g_mouse_inside, next);
    if (previous == next) {
        return;
    }

    WireHidEvent event;
    ZeroMemory(&event, sizeof(event));
    event.type = inside ? WH_EVT_CAPTURE_ENTER : WH_EVT_CAPTURE_LEAVE;
    event.timestamp_ms = timestamp_ms;
    event.x = point.x;
    event.y = point.y;
    event.flags = inside ? WH_FLAG_MOUSE_INSIDE : 0;
    push_event(&event);
}

static void sync_current_mouse_inside_state(void) {
    POINT point;
    if (!GetCursorPos(&point)) {
        return;
    }

    update_mouse_inside_state(point_inside_capture_rect(&point), GetTickCount(), point);
}

static uint32_t button_flag_from_mouse_data(ULONG_PTR mouse_data_highword) {
    switch (mouse_data_highword) {
        case XBUTTON1:
            return WH_FLAG_X1_BUTTON;
        case XBUTTON2:
            return WH_FLAG_X2_BUTTON;
        default:
            return 0;
    }
}

static LRESULT CALLBACK keyboard_hook_proc(int code, WPARAM w_param, LPARAM l_param) {
    if (code == HC_ACTION) {
        const KBDLLHOOKSTRUCT* keyboard = (const KBDLLHOOKSTRUCT*)l_param;
        const int is_key_down = (w_param == WM_KEYDOWN || w_param == WM_SYSKEYDOWN);
        const int is_key_up = (w_param == WM_KEYUP || w_param == WM_SYSKEYUP);

        WireHidEvent event;
        ZeroMemory(&event, sizeof(event));
        event.timestamp_ms = keyboard->time;
        event.vk_code = keyboard->vkCode;
        event.scan_code = keyboard->scanCode;
        event.data = (int32_t)w_param;
        event.type = is_key_down ? WH_EVT_KEY_DOWN : WH_EVT_KEY_UP;

        if ((keyboard->flags & LLKHF_EXTENDED) != 0) {
            event.flags |= WH_FLAG_EXTENDED;
        }
        if ((keyboard->flags & LLKHF_INJECTED) != 0) {
            event.flags |= WH_FLAG_INJECTED;
        }
        if ((keyboard->flags & LLKHF_ALTDOWN) != 0) {
            event.flags |= WH_FLAG_ALTDOWN;
        }

        if (keyboard->vkCode == VK_LCONTROL || keyboard->vkCode == VK_RCONTROL || keyboard->vkCode == VK_CONTROL) {
            atomic_store_bool(&g_ctrl_down, is_key_down && !is_key_up);
        }
        if (keyboard->vkCode == VK_LMENU || keyboard->vkCode == VK_RMENU || keyboard->vkCode == VK_MENU) {
            atomic_store_bool(&g_alt_down, is_key_down && !is_key_up);
        }

        push_event(&event);

        const int reserved_escape = keyboard->vkCode == VK_ESCAPE;
        const int reserved_hotkey = keyboard->vkCode == VK_F12 && atomic_load_bool(&g_ctrl_down) && atomic_load_bool(&g_alt_down);

        if (atomic_load_bool(&g_remote_active) && atomic_load_bool(&g_mouse_inside) &&
            atomic_load_bool(&g_keyboard_capture) && atomic_load_bool(&g_swallow_keyboard) &&
            (keyboard->flags & LLKHF_INJECTED) == 0 && !reserved_escape && !reserved_hotkey) {
            return 1;
        }
    }

    return CallNextHookEx(NULL, code, w_param, l_param);
}

static LRESULT CALLBACK mouse_hook_proc(int code, WPARAM w_param, LPARAM l_param) {
    if (code == HC_ACTION) {
        const MSLLHOOKSTRUCT* mouse = (const MSLLHOOKSTRUCT*)l_param;
        const int inside_capture = point_inside_capture_rect(&mouse->pt);
        update_mouse_inside_state(inside_capture, mouse->time, mouse->pt);

        if (atomic_load_bool(&g_remote_active) && atomic_load_bool(&g_mouse_capture) && inside_capture) {
            WireHidEvent event;
            int recognized = 1;
            ZeroMemory(&event, sizeof(event));
            event.timestamp_ms = mouse->time;
            event.x = mouse->pt.x;
            event.y = mouse->pt.y;
            event.flags = WH_FLAG_MOUSE_INSIDE;

            if ((mouse->flags & LLMHF_INJECTED) != 0) {
                event.flags |= WH_FLAG_INJECTED;
            }

            switch (w_param) {
                case WM_MOUSEMOVE:
                    event.type = WH_EVT_MOUSE_MOVE;
                    break;
                case WM_LBUTTONDOWN:
                    event.type = WH_EVT_MOUSE_BUTTON_DOWN;
                    event.flags |= WH_FLAG_LEFT_BUTTON;
                    break;
                case WM_LBUTTONUP:
                    event.type = WH_EVT_MOUSE_BUTTON_UP;
                    event.flags |= WH_FLAG_LEFT_BUTTON;
                    break;
                case WM_RBUTTONDOWN:
                    event.type = WH_EVT_MOUSE_BUTTON_DOWN;
                    event.flags |= WH_FLAG_RIGHT_BUTTON;
                    break;
                case WM_RBUTTONUP:
                    event.type = WH_EVT_MOUSE_BUTTON_UP;
                    event.flags |= WH_FLAG_RIGHT_BUTTON;
                    break;
                case WM_MBUTTONDOWN:
                    event.type = WH_EVT_MOUSE_BUTTON_DOWN;
                    event.flags |= WH_FLAG_MIDDLE_BUTTON;
                    break;
                case WM_MBUTTONUP:
                    event.type = WH_EVT_MOUSE_BUTTON_UP;
                    event.flags |= WH_FLAG_MIDDLE_BUTTON;
                    break;
                case WM_XBUTTONDOWN:
                    event.type = WH_EVT_MOUSE_BUTTON_DOWN;
                    event.flags |= button_flag_from_mouse_data(HIWORD(mouse->mouseData));
                    break;
                case WM_XBUTTONUP:
                    event.type = WH_EVT_MOUSE_BUTTON_UP;
                    event.flags |= button_flag_from_mouse_data(HIWORD(mouse->mouseData));
                    break;
                case WM_MOUSEWHEEL:
                    event.type = WH_EVT_MOUSE_WHEEL;
                    event.data = (int16_t)HIWORD(mouse->mouseData);
                    break;
                default:
                    recognized = 0;
                    break;
            }

            if (recognized) {
                push_event(&event);
            }

            if (recognized && w_param != WM_MOUSEMOVE && atomic_load_bool(&g_swallow_mouse_buttons) &&
                (mouse->flags & LLMHF_INJECTED) == 0) {
                return 1;
            }
        }
    }

    return CallNextHookEx(NULL, code, w_param, l_param);
}

static DWORD WINAPI hook_thread_proc(LPVOID parameter) {
    (void)parameter;

    ensure_initialized();
    clear_last_error_message();
    g_hook_thread_id = GetCurrentThreadId();

    MSG message;
    PeekMessageW(&message, NULL, WM_USER, WM_USER, PM_NOREMOVE);

    HMODULE module = get_current_module();
    if (module == NULL) {
        set_last_error_message(L"Unable to resolve current module handle.");
        atomic_store_bool(&g_running, 0);
        g_hook_thread_id = 0;
        return 1;
    }

    g_keyboard_hook = SetWindowsHookExW(WH_KEYBOARD_LL, keyboard_hook_proc, module, 0);
    if (g_keyboard_hook == NULL) {
        set_last_error_message(L"Failed to install low-level keyboard hook.");
        atomic_store_bool(&g_running, 0);
        g_hook_thread_id = 0;
        return 2;
    }

    g_mouse_hook = SetWindowsHookExW(WH_MOUSE_LL, mouse_hook_proc, module, 0);
    if (g_mouse_hook == NULL) {
        UnhookWindowsHookEx(g_keyboard_hook);
        g_keyboard_hook = NULL;
        set_last_error_message(L"Failed to install low-level mouse hook.");
        atomic_store_bool(&g_running, 0);
        g_hook_thread_id = 0;
        return 3;
    }

    atomic_store_bool(&g_running, 1);

    WireHidEvent started;
    ZeroMemory(&started, sizeof(started));
    started.type = WH_EVT_HOOK_STARTED;
    started.timestamp_ms = GetTickCount();
    push_event(&started);

    while (!atomic_load_bool(&g_stop_requested)) {
        const BOOL result = GetMessageW(&message, NULL, 0, 0);
        if (result == 0) {
            break;
        }
        if (result == -1) {
            set_last_error_message(L"Hook message loop failed.");
            break;
        }
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    if (g_keyboard_hook != NULL) {
        UnhookWindowsHookEx(g_keyboard_hook);
        g_keyboard_hook = NULL;
    }
    if (g_mouse_hook != NULL) {
        UnhookWindowsHookEx(g_mouse_hook);
        g_mouse_hook = NULL;
    }

    atomic_store_bool(&g_running, 0);
    g_hook_thread_id = 0;

    WireHidEvent stopped;
    ZeroMemory(&stopped, sizeof(stopped));
    stopped.type = WH_EVT_HOOK_STOPPED;
    stopped.timestamp_ms = GetTickCount();
    push_event(&stopped);

    return 0;
}

int wirehid_start(void) {
    ensure_initialized();

    if (atomic_load_bool(&g_running)) {
        return 1;
    }

    if (g_hook_thread != NULL) {
        WaitForSingleObject(g_hook_thread, 1000);
        CloseHandle(g_hook_thread);
        g_hook_thread = NULL;
    }

    atomic_store_bool(&g_stop_requested, 0);
    clear_last_error_message();

    g_hook_thread = CreateThread(NULL, 0, hook_thread_proc, NULL, 0, NULL);
    if (g_hook_thread == NULL) {
        set_last_error_message(L"Failed to create hook thread.");
        return 0;
    }

    for (int i = 0; i < 100; ++i) {
        if (atomic_load_bool(&g_running)) {
            return 1;
        }
        if (WaitForSingleObject(g_hook_thread, 0) == WAIT_OBJECT_0) {
            CloseHandle(g_hook_thread);
            g_hook_thread = NULL;
            return 0;
        }
        Sleep(10);
    }

    return 0;
}

void wirehid_stop(void) {
    ensure_initialized();
    atomic_store_bool(&g_stop_requested, 1);

    if (g_hook_thread_id != 0) {
        PostThreadMessageW(g_hook_thread_id, WM_QUIT, 0, 0);
    }

    if (g_hook_thread != NULL) {
        WaitForSingleObject(g_hook_thread, 3000);
        CloseHandle(g_hook_thread);
        g_hook_thread = NULL;
    }

    g_hook_thread_id = 0;
    atomic_store_bool(&g_running, 0);
}

int wirehid_is_running(void) {
    return atomic_load_bool(&g_running) ? 1 : 0;
}

void wirehid_set_remote_active(int active) {
    atomic_store_bool(&g_remote_active, active != 0);
    sync_current_mouse_inside_state();
}

void wirehid_set_keyboard_capture(int enabled) {
    atomic_store_bool(&g_keyboard_capture, enabled != 0);
}

void wirehid_set_mouse_capture(int enabled) {
    atomic_store_bool(&g_mouse_capture, enabled != 0);
}

void wirehid_set_swallow_keyboard(int enabled) {
    atomic_store_bool(&g_swallow_keyboard, enabled != 0);
}

void wirehid_set_swallow_mouse_buttons(int enabled) {
    atomic_store_bool(&g_swallow_mouse_buttons, enabled != 0);
}

void wirehid_set_swallow_input(int enabled) {
    const int active = enabled != 0;
    atomic_store_bool(&g_swallow_keyboard, active);
    atomic_store_bool(&g_swallow_mouse_buttons, active);
}

void wirehid_set_capture_rect(int left, int top, int right, int bottom) {
    ensure_initialized();
    EnterCriticalSection(&g_state_lock);
    g_capture_rect.left = left;
    g_capture_rect.top = top;
    g_capture_rect.right = right;
    g_capture_rect.bottom = bottom;
    g_has_capture_rect = right > left && bottom > top;
    LeaveCriticalSection(&g_state_lock);

    sync_current_mouse_inside_state();
}

int wirehid_poll_events(WireHidEvent* buffer, int capacity) {
    if (buffer == NULL || capacity <= 0) {
        return 0;
    }

    ensure_initialized();
    EnterCriticalSection(&g_queue_lock);

    const int count = (int)((g_queue_count < (size_t)capacity) ? g_queue_count : (size_t)capacity);
    for (int i = 0; i < count; ++i) {
        buffer[i] = g_event_queue[g_queue_head];
        g_queue_head = (g_queue_head + 1) % WIREHID_QUEUE_CAPACITY;
        g_queue_count--;
    }

    LeaveCriticalSection(&g_queue_lock);
    return count;
}

int wirehid_get_queue_depth(void) {
    ensure_initialized();
    EnterCriticalSection(&g_queue_lock);
    const int count = (int)g_queue_count;
    LeaveCriticalSection(&g_queue_lock);
    return count;
}

int wirehid_get_last_error(wchar_t* buffer, int capacity) {
    if (buffer == NULL || capacity <= 0) {
        return 0;
    }

    ensure_initialized();
    EnterCriticalSection(&g_error_lock);
    wcsncpy(buffer, g_last_error, (size_t)capacity - 1);
    buffer[capacity - 1] = L'\0';
    const int length = (int)wcslen(g_last_error);
    LeaveCriticalSection(&g_error_lock);
    return length;
}
