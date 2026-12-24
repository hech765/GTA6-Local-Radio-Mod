#include "input.hpp"
#include <xinput.h>

namespace lr {
namespace {

using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);

XInputGetStateFn get_xinput_fn() {
    static XInputGetStateFn fn = []() -> XInputGetStateFn {
        for (const wchar_t* dll : { L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll" }) {
            HMODULE h = GetModuleHandleW(dll);
            if (!h) h = LoadLibraryW(dll);
            if (h) {
                auto p = reinterpret_cast<XInputGetStateFn>(GetProcAddress(h, "XInputGetState"));
                if (p) return p;
            }
        }
        return nullptr;
    }();
    return fn;
}

bool game_window_focused() {
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

bool rising_edge(int vk, bool& prev) {
    if (vk <= 0) { prev = false; return false; }
    bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    bool fired = down && !prev;
    prev = down;
    return fired;
}

bool repeat_key(bool down, ULONGLONG now_ms, ULONGLONG& next_ms) {
    if (!down) {
        next_ms = 0;
        return false;
    }
    if (next_ms == 0) {
        next_ms = now_ms + 300; // initial hold delay
        return true;
    }
    if (now_ms >= next_ms) {
        next_ms = now_ms + 90;  // smooth repeat rate
        return true;
    }
    return false;
}

} // namespace

InputPoller::InputPoller(const ControlKeys& keys) : keys_(keys) {}

ControlAction InputPoller::poll() {
    if (!game_window_focused()) {
        prev_next_ = prev_prev_ = prev_pause_ = prev_rescan_ = false;
        prev_pad_next_ = prev_pad_prev_ = prev_pad_pause_ = false;
        vup_next_ms_ = vdown_next_ms_ = pad_vup_next_ms_ = pad_vdown_next_ms_ = 0;
        return ControlAction::None;
    }

    const ULONGLONG now = GetTickCount64();

    if (rising_edge(keys_.next_vk, prev_next_))   { using_gamepad_ = false; return ControlAction::NextTrack; }
    if (rising_edge(keys_.prev_vk, prev_prev_))   { using_gamepad_ = false; return ControlAction::PrevTrack; }
    if (rising_edge(keys_.pause_vk, prev_pause_)) { using_gamepad_ = false; return ControlAction::PlayPause; }
    if (rising_edge(keys_.rescan_vk, prev_rescan_)) { using_gamepad_ = false; return ControlAction::Rescan; }

    bool kb_vup = keys_.vol_up_vk > 0 && (GetAsyncKeyState(keys_.vol_up_vk) & 0x8000) != 0;
    bool kb_vdown = keys_.vol_down_vk > 0 && (GetAsyncKeyState(keys_.vol_down_vk) & 0x8000) != 0;
    if (repeat_key(kb_vup, now, vup_next_ms_))     { using_gamepad_ = false; return ControlAction::VolUp; }
    if (repeat_key(kb_vdown, now, vdown_next_ms_)) { using_gamepad_ = false; return ControlAction::VolDown; }

    if (keys_.controller_wheel_skip) {
        if (auto xi = get_xinput_fn()) {
            WORD merged = 0;
            bool any_next = false, any_prev = false, any_pause = false;
            bool any_vup = false, any_vdown = false;
            for (DWORD i = 0; i < 4; ++i) {
                XINPUT_STATE st{};
                if (xi(i, &st) == ERROR_SUCCESS) {
                    WORD b = st.Gamepad.wButtons;
                    merged |= b;
                    // Hold D-pad Left (radio wheel) + B (next), X (prev), Y (vol+), LS (vol-), RS (pause)
                    if (b & XINPUT_GAMEPAD_DPAD_LEFT) {
                        if (b & XINPUT_GAMEPAD_B) any_next = true;
                        if (b & XINPUT_GAMEPAD_X) any_prev = true;
                        if (b & XINPUT_GAMEPAD_RIGHT_THUMB) any_pause = true;
                        if (b & XINPUT_GAMEPAD_Y) any_vup = true;
                        if (b & XINPUT_GAMEPAD_LEFT_THUMB) any_vdown = true;
                    }
                }
            }
            if (merged != 0 && merged != last_pad_buttons_) {
                using_gamepad_ = true;
            }
            last_pad_buttons_ = merged;

            bool fired_next = any_next && !prev_pad_next_;
            bool fired_prev = any_prev && !prev_pad_prev_;
            bool fired_pause = any_pause && !prev_pad_pause_;
            prev_pad_next_ = any_next;
            prev_pad_prev_ = any_prev;
            prev_pad_pause_ = any_pause;

            if (fired_next)  return ControlAction::NextTrack;
            if (fired_prev)  return ControlAction::PrevTrack;
            if (fired_pause) return ControlAction::PlayPause;
            if (repeat_key(any_vup, now, pad_vup_next_ms_))     return ControlAction::VolUp;
            if (repeat_key(any_vdown, now, pad_vdown_next_ms_)) return ControlAction::VolDown;
        }
    }
    return ControlAction::None;
}

int parse_vk_name(const std::string& raw, int fallback_vk) {
    std::string s = to_lower_ascii(trim(raw));
    if (s.empty()) return fallback_vk;
    if (s == "none" || s == "0") return 0;
    if (s == "end") return VK_END;
    if (s == "home") return VK_HOME;
    if (s == "pause") return VK_PAUSE;
    if (s == "insert") return VK_INSERT;
    if (s == "delete") return VK_DELETE;
    if (s == "pgup" || s == "pageup") return VK_PRIOR;
    if (s == "pgdn" || s == "pagedown") return VK_NEXT;
    if (s == "+" || s == "=" || s == "plus" || s == "equals") return VK_OEM_PLUS;
    if (s == "-" || s == "minus") return VK_OEM_MINUS;
    if (s == "[") return VK_OEM_4;
    if (s == "]") return VK_OEM_6;
    if (s == "media_next") return VK_MEDIA_NEXT_TRACK;
    if (s == "media_prev") return VK_MEDIA_PREV_TRACK;
    if (s == "media_play_pause") return VK_MEDIA_PLAY_PAUSE;
    if (s.size() == 1 && s[0] >= 'a' && s[0] <= 'z') return 'A' + (s[0] - 'a');
    if (s.size() == 1 && s[0] >= '0' && s[0] <= '9') return '0' + (s[0] - '0');
    if (s.size() >= 2 && s[0] == 'f') {
        int fn = std::atoi(s.c_str() + 1);
        if (fn >= 1 && fn <= 12) return VK_F1 + (fn - 1);
    }
    if (s.rfind("0x", 0) == 0) {
        return static_cast<int>(std::strtol(s.c_str(), nullptr, 16));
    }
    return fallback_vk;
}

std::string vk_to_label(int vk) {
    switch (vk) {
        case 0: return "";
        case VK_END: return "END";
        case VK_HOME: return "HOME";
        case VK_PAUSE: return "PAUSE";
        case VK_INSERT: return "INS";
        case VK_DELETE: return "DEL";
        case VK_PRIOR: return "PGUP";
        case VK_NEXT: return "PGDN";
        case VK_OEM_PLUS: return "+";
        case VK_OEM_MINUS: return "-";
        case VK_OEM_4: return "[";
        case VK_OEM_6: return "]";
        case VK_MEDIA_NEXT_TRACK: return "NEXT";
        case VK_MEDIA_PREV_TRACK: return "PREV";
        case VK_MEDIA_PLAY_PAUSE: return "PLAY";
        default: break;
    }
    if (vk >= 'A' && vk <= 'Z') return std::string(1, static_cast<char>(vk));
    if (vk >= '0' && vk <= '9') return std::string(1, static_cast<char>(vk));
    if (vk >= VK_F1 && vk <= VK_F12) return "F" + std::to_string(vk - VK_F1 + 1);
    char buf[16];
    snprintf(buf, sizeof(buf), "0x%X", vk);
    return buf;
}

} // namespace lr
