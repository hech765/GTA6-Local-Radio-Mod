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

void sample_key(int vk, bool& held, bool& tapped) {
    if (vk <= 0) {
        held = false;
        tapped = false;
        return;
    }
    SHORT s = GetAsyncKeyState(vk);
    held = (s & 0x8000) != 0;
    tapped = (s & 0x0001) != 0;
}

bool rising_edge(int vk, bool& prev) {
    bool held = false, tapped = false;
    sample_key(vk, held, tapped);
    bool fired = !prev && (held || tapped);
    prev = held;
    return fired;
}

bool repeat_key(bool held, bool tapped, ULONGLONG now_ms, ULONGLONG& next_ms) {
    if (!held) {
        // Catch quick taps that started and finished during Sleep() without double-firing on release
        bool quick_tap = (next_ms == 0) && tapped;
        next_ms = 0;
        return quick_tap;
    }
    if (next_ms == 0) {
        next_ms = now_ms + 160; // snappy initial hold delay
        return true;
    }
    if (now_ms >= next_ms) {
        next_ms = now_ms + 45;  // smooth ~22 steps/sec repeat rate
        return true;
    }
    return false;
}

} // namespace

InputPoller::InputPoller(const ControlKeys& keys) : keys_(keys) {}

ControlAction InputPoller::poll() {
    if (!game_window_focused()) {
        // Drain GetAsyncKeyState 0x0001 latch bits while unfocused so alt-tabbed typing never fires on return
        for (int vk : { keys_.next_vk, keys_.prev_vk, keys_.pause_vk, keys_.rescan_vk,
                        keys_.vol_up_vk, keys_.vol_down_vk,
                        keys_.vol_up_vk == VK_OEM_PLUS ? VK_ADD : 0,
                        keys_.vol_down_vk == VK_OEM_MINUS ? VK_SUBTRACT : 0 }) {
            if (vk > 0) (void)GetAsyncKeyState(vk);
        }
        prev_next_ = prev_prev_ = prev_pause_ = prev_rescan_ = false;
        prev_pad_next_ = prev_pad_prev_ = prev_pad_pause_ = false;
        vup_next_ms_ = vdown_next_ms_ = pad_vup_next_ms_ = pad_vdown_next_ms_ = 0;
        holding_volume_ = false;
        return ControlAction::None;
    }

    const ULONGLONG now = GetTickCount64();

    // Sample volume keys first so holding_volume_ is always fresh even if another key fires
    bool kb_vup_held = false, kb_vup_tap = false;
    bool kb_vdown_held = false, kb_vdown_tap = false;
    sample_key(keys_.vol_up_vk, kb_vup_held, kb_vup_tap);
    sample_key(keys_.vol_down_vk, kb_vdown_held, kb_vdown_tap);
    if (keys_.vol_up_vk == VK_OEM_PLUS) {
        bool nh = false, nt = false;
        sample_key(VK_ADD, nh, nt);
        kb_vup_held = kb_vup_held || nh;
        kb_vup_tap = kb_vup_tap || nt;
    }
    if (keys_.vol_down_vk == VK_OEM_MINUS) {
        bool nh = false, nt = false;
        sample_key(VK_SUBTRACT, nh, nt);
        kb_vdown_held = kb_vdown_held || nh;
        kb_vdown_tap = kb_vdown_tap || nt;
    }

    holding_volume_ = kb_vup_held || kb_vdown_held;

    if (rising_edge(keys_.next_vk, prev_next_))   { using_gamepad_ = false; return ControlAction::NextTrack; }
    if (rising_edge(keys_.prev_vk, prev_prev_))   { using_gamepad_ = false; return ControlAction::PrevTrack; }
    if (rising_edge(keys_.pause_vk, prev_pause_)) { using_gamepad_ = false; return ControlAction::PlayPause; }
    if (rising_edge(keys_.rescan_vk, prev_rescan_)) { using_gamepad_ = false; return ControlAction::Rescan; }

    if (repeat_key(kb_vup_held, kb_vup_tap, now, vup_next_ms_))     { using_gamepad_ = false; return ControlAction::VolUp; }
    if (repeat_key(kb_vdown_held, kb_vdown_tap, now, vdown_next_ms_)) { using_gamepad_ = false; return ControlAction::VolDown; }

    if (keys_.controller_wheel_skip) {
        if (auto xi = get_xinput_fn()) {
            WORD merged = 0;
            bool any_next = false, any_prev = false, any_pause = false;
            bool any_vup = false, any_vdown = false;
            auto read_slot = [&](DWORD idx) -> bool {
                XINPUT_STATE st{};
                if (xi(idx, &st) != ERROR_SUCCESS) return false;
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
                return true;
            };
            if (active_pad_slot_ >= 0) {
                if (!read_slot(static_cast<DWORD>(active_pad_slot_))) {
                    active_pad_slot_ = -1;
                    next_pad_probe_ms_ = now + 2000;
                }
            } else if (now >= next_pad_probe_ms_) {
                next_pad_probe_ms_ = now + 2000;
                for (DWORD i = 0; i < 4; ++i) {
                    if (read_slot(i)) {
                        active_pad_slot_ = static_cast<int>(i);
                        break;
                    }
                }
            }
            if (merged != 0 && merged != last_pad_buttons_) {
                using_gamepad_ = true;
            }
            last_pad_buttons_ = merged;
            holding_volume_ = holding_volume_ || any_vup || any_vdown;

            bool fired_next = any_next && !prev_pad_next_;
            bool fired_prev = any_prev && !prev_pad_prev_;
            bool fired_pause = any_pause && !prev_pad_pause_;
            prev_pad_next_ = any_next;
            prev_pad_prev_ = any_prev;
            prev_pad_pause_ = any_pause;

            if (fired_next)  return ControlAction::NextTrack;
            if (fired_prev)  return ControlAction::PrevTrack;
            if (fired_pause) return ControlAction::PlayPause;
            if (repeat_key(any_vup, false, now, pad_vup_next_ms_))     return ControlAction::VolUp;
            if (repeat_key(any_vdown, false, now, pad_vdown_next_ms_)) return ControlAction::VolDown;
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
        case VK_END: return "End";
        case VK_HOME: return "Home";
        case VK_PAUSE: return "Pause";
        case VK_INSERT: return "Ins";
        case VK_DELETE: return "Del";
        case VK_PRIOR: return "PgUp";
        case VK_NEXT: return "PgDn";
        case VK_OEM_PLUS: return "+";
        case VK_OEM_MINUS: return "-";
        case VK_OEM_4: return "[";
        case VK_OEM_6: return "]";
        case VK_MEDIA_NEXT_TRACK: return "Next";
        case VK_MEDIA_PREV_TRACK: return "Prev";
        case VK_MEDIA_PLAY_PAUSE: return "Play";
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
