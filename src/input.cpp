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

} // namespace

InputPoller::InputPoller(const ControlKeys& keys) : keys_(keys) {}

ControlAction InputPoller::poll() {
    if (!game_window_focused()) {
        prev_next_ = prev_prev_ = prev_pause_ = prev_vup_ = prev_vdown_ = prev_rescan_ = false;
        prev_pad_next_ = prev_pad_prev_ = false;
        return ControlAction::None;
    }

    if (rising_edge(keys_.next_vk, prev_next_))   return ControlAction::NextTrack;
    if (rising_edge(keys_.prev_vk, prev_prev_))   return ControlAction::PrevTrack;
    if (rising_edge(keys_.pause_vk, prev_pause_)) return ControlAction::PlayPause;
    if (rising_edge(keys_.vol_up_vk, prev_vup_))  return ControlAction::VolUp;
    if (rising_edge(keys_.vol_down_vk, prev_vdown_)) return ControlAction::VolDown;
    if (rising_edge(keys_.rescan_vk, prev_rescan_))  return ControlAction::Rescan;

    if (keys_.controller_wheel_skip) {
        if (auto xi = get_xinput_fn()) {
            bool any_next = false, any_prev = false;
            for (DWORD i = 0; i < 4; ++i) {
                XINPUT_STATE st{};
                if (xi(i, &st) == ERROR_SUCCESS) {
                    WORD b = st.Gamepad.wButtons;
                    // Hold D-pad Left (radio wheel) + B (next) or X (prev)
                    if (b & XINPUT_GAMEPAD_DPAD_LEFT) {
                        if (b & XINPUT_GAMEPAD_B) any_next = true;
                        if (b & XINPUT_GAMEPAD_X) any_prev = true;
                    }
                }
            }
            bool fired_next = any_next && !prev_pad_next_;
            bool fired_prev = any_prev && !prev_pad_prev_;
            prev_pad_next_ = any_next;
            prev_pad_prev_ = any_prev;
            if (fired_next) return ControlAction::NextTrack;
            if (fired_prev) return ControlAction::PrevTrack;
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

} // namespace lr
