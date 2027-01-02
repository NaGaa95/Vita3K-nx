#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace touch_mapping {

constexpr size_t slot_count = 8;
constexpr int max_x = 1919;

enum class Button : uint8_t {
    None, A, B, X, Y, L, R, ZL, ZR, StickL, StickR, Up, Down, Left, Right, Plus, Minus, Count
};
enum class Panel : uint8_t { Front, Rear };
enum class Mode { Off, RearPreset, Custom };
// A press slides the finger from the point, once, instead of holding it there
enum class Swipe : uint8_t { None, Right, Left, Up, Down, Count };
constexpr int swipe_length = 480; // a quarter of the screen's width
constexpr int swipe_samples = 10; // about a sixth of a second

inline constexpr std::array<std::string_view, static_cast<size_t>(Button::Count)> button_names = {
    "none", "a", "b", "x", "y", "l", "r", "zl", "zr", "ls", "rs", "up", "down", "left", "right", "plus", "minus"
};

inline constexpr std::array<std::string_view, static_cast<size_t>(Swipe::Count)> swipe_names = {
    "none", "right", "left", "up", "down"
};

struct Binding {
    Button button = Button::None;
    Panel panel = Panel::Front;
    int x = 960;
    int y = 544;
    Swipe swipe = Swipe::None;
};
using Bindings = std::array<Binding, slot_count>;

constexpr int min_y(Panel panel) { return panel == Panel::Rear ? 108 : 0; }
constexpr int max_y(Panel panel) { return panel == Panel::Rear ? 889 : 1087; }

// Where the finger of a swipe is at a sample, from 0 (the point) to swipe_samples - 1 (its end)
inline Binding swiped(Binding binding, int sample) {
    const int moved = swipe_length * sample / (swipe_samples - 1);
    const int dx = binding.swipe == Swipe::Right ? moved : binding.swipe == Swipe::Left ? -moved : 0;
    const int dy = binding.swipe == Swipe::Down ? moved : binding.swipe == Swipe::Up ? -moved : 0;
    binding.x = std::clamp(binding.x + dx, 0, max_x);
    binding.y = std::clamp(binding.y + dy, min_y(binding.panel), max_y(binding.panel));
    return binding;
}

inline Mode parse_mode(std::string_view text) {
    if (text == "custom")
        return Mode::Custom;
    return text == "rear" ? Mode::RearPreset : Mode::Off;
}

inline Bindings rear_preset(bool swap_shoulders = false) {
    Bindings bindings{};
    bindings[0] = { swap_shoulders ? Button::L : Button::ZL, Panel::Rear, 480, 300 };
    bindings[1] = { swap_shoulders ? Button::R : Button::ZR, Panel::Rear, 1440, 300 };
    bindings[2] = { Button::StickL, Panel::Rear, 480, 695 };
    bindings[3] = { Button::StickR, Panel::Rear, 1440, 695 };
    return bindings;
}

inline bool parse_coordinate(std::string_view text, int &value) {
    if (text.empty())
        return false;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size();
}

inline Bindings parse_bindings(std::string_view text, bool swap_shoulders = false) {
    if (text.empty())
        return rear_preset(swap_shoulders);

    Bindings bindings{};
    for (size_t slot = 0; slot < bindings.size() && !text.empty(); ++slot) {
        const size_t end = text.find(';');
        std::string_view entry = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        // The fifth field is there for a swipe only
        std::array<std::string_view, 5> fields{};
        size_t count = 0;
        for (bool more = true; more && count <= fields.size(); ++count) {
            const size_t comma = entry.find(',');
            more = comma != std::string_view::npos;
            if (count < fields.size())
                fields[count] = entry.substr(0, comma);
            if (more)
                entry.remove_prefix(comma + 1);
        }
        if (count < 4 || count > fields.size() || (fields[1] != "front" && fields[1] != "rear"))
            continue;
        const auto swipe = count == 4 ? swipe_names.begin() : std::find(swipe_names.begin(), swipe_names.end(), fields[4]);
        if (swipe == swipe_names.end())
            continue;
        const auto button = std::find(button_names.begin(), button_names.end(), fields[0]);
        int x = 0, y = 0;
        if (button == button_names.end() || !parse_coordinate(fields[2], x) || !parse_coordinate(fields[3], y))
            continue;
        const Panel panel = fields[1] == "rear" ? Panel::Rear : Panel::Front;
        bindings[slot] = { static_cast<Button>(button - button_names.begin()), panel,
            std::clamp(x, 0, max_x), std::clamp(y, min_y(panel), max_y(panel)),
            static_cast<Swipe>(swipe - swipe_names.begin()) };
    }
    return bindings;
}

inline std::string serialize(const Bindings &bindings) {
    std::string text;
    for (const Binding &binding : bindings) {
        if (!text.empty())
            text += ';';
        text += button_names[static_cast<size_t>(binding.button)];
        text += binding.panel == Panel::Rear ? ",rear," : ",front,";
        text += std::to_string(std::clamp(binding.x, 0, max_x)) + ',';
        text += std::to_string(std::clamp(binding.y, min_y(binding.panel), max_y(binding.panel)));
        if (binding.swipe != Swipe::None)
            text += ',' + std::string(swipe_names[static_cast<size_t>(binding.swipe)]);
    }
    return text;
}

// A game's own touch buttons (the in-game Touch buttons screen): the same
// entries, only those in use; none at all is "" (not the rear preset).
inline Bindings parse_own(std::string_view text) {
    return text.empty() ? Bindings{} : parse_bindings(text);
}

inline std::string serialize_used(const Bindings &bindings) {
    Bindings used{};
    size_t count = 0;
    for (const Binding &binding : bindings)
        if (binding.button != Button::None)
            used[count++] = binding;
    if (count == 0)
        return {};
    std::string text = serialize(used);
    // serialize() writes every slot: drop the unused ones after the last used.
    size_t end = 0;
    for (size_t i = 0; i < count; ++i)
        end = text.find(';', end + (i ? 1 : 0));
    return end == std::string::npos ? text : text.substr(0, end);
}

// A game's own buttons first, then those of `base` (the rear touchpad's
// setting) whose button is not one of them, while slots last.
inline Bindings merge(const Bindings &own, const Bindings &base) {
    Bindings out{};
    size_t count = 0;
    for (const Binding &binding : own)
        if (binding.button != Button::None && count < out.size())
            out[count++] = binding;
    for (const Binding &binding : base) {
        if (binding.button == Button::None || count >= out.size())
            continue;
        const bool taken = std::any_of(own.begin(), own.end(), [&](const Binding &o) { return o.button == binding.button; });
        if (!taken)
            out[count++] = binding;
    }
    return out;
}

template <typename Mask>
struct Presses {
    uint8_t slots = 0;
    Mask consumed = 0;
};

template <typename Mask>
inline Presses<Mask> pressed_bindings(const Bindings &bindings, Mask held,
    const std::array<Mask, static_cast<size_t>(Button::Count)> &buttons) {
    Presses<Mask> pressed;
    for (size_t i = 0; i < bindings.size(); ++i) {
        const Mask button = buttons[static_cast<size_t>(bindings[i].button)];
        if (button && (held & button)) {
            pressed.slots |= static_cast<uint8_t>(1u << i);
            pressed.consumed |= button;
        }
    }
    return pressed;
}

class Contacts {
    std::array<int, slot_count> ids = { -1, -1, -1, -1, -1, -1, -1, -1 };
    std::array<int, slot_count> swipe_left{}; // samples that a swipe still has
    uint8_t pressed_before = 0;
    int next_id = 64;

public:
    template <typename Emit>
    void update(const Bindings &bindings, uint8_t pressed, uint8_t sampled_panels, Emit emit) {
        for (size_t i = 0; i < bindings.size(); ++i) {
            const Binding &binding = bindings[i];
            const bool sampled = binding.button != Button::None && (sampled_panels & (1u << static_cast<unsigned>(binding.panel)));
            // Each press is a new swipe, which goes to its end even if the button is let go of
            if (!sampled || binding.swipe == Swipe::None) {
                swipe_left[i] = 0;
            } else if (pressed & ~pressed_before & (1u << i)) {
                swipe_left[i] = swipe_samples;
                ids[i] = -1;
            }
            if (!sampled || (binding.swipe == Swipe::None ? !(pressed & (1u << i)) : swipe_left[i] == 0)) {
                ids[i] = -1;
                continue;
            }
            // Physical contacts use 0..63; mapped contacts use 64..127.
            if (ids[i] < 0) {
                while (std::find(ids.begin(), ids.end(), next_id) != ids.end())
                    next_id = 64 + ((next_id + 1) & 63);
                ids[i] = next_id;
                next_id = 64 + ((next_id + 1) & 63);
            }
            const Binding contact = binding.swipe == Swipe::None ? binding : swiped(binding, swipe_samples - swipe_left[i]--);
            if (!emit(contact, static_cast<uint8_t>(ids[i])))
                ids[i] = -1;
        }
        pressed_before = pressed;
    }
};

// A shortcut: the buttons that do something once they alone are held together for a moment. It is
// saved as "ls+rs" ("off" for none), and is a bit for each Button here.
constexpr uint64_t shortcut_hold_ns = 500'000'000;

constexpr uint32_t button_bit(Button button) { return 1u << static_cast<unsigned>(button); }
// The in-game menu's own: no shortcut can have all three
constexpr uint32_t menu_shortcut = button_bit(Button::L) | button_bit(Button::R) | button_bit(Button::Plus);

inline constexpr std::array<std::string_view, static_cast<size_t>(Button::Count)> shortcut_labels = {
    "", "A", "B", "X", "Y", "L", "R", "ZL", "ZR", "L3", "R3", "D-pad up", "D-pad down", "D-pad left", "D-pad right", "Plus", "Minus"
};

inline uint32_t parse_shortcut(std::string_view text) {
    uint32_t buttons = 0;
    while (!text.empty()) {
        const size_t end = text.find('+');
        const auto name = std::find(button_names.begin() + 1, button_names.end(), text.substr(0, end));
        if (name == button_names.end())
            return 0;
        buttons |= 1u << (name - button_names.begin());
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
    }
    return buttons;
}

template <typename Name>
inline std::string join_shortcut(uint32_t buttons, std::string_view separator, Name name) {
    std::string text;
    for (size_t i = 1; i < button_names.size(); ++i) {
        if (!(buttons & (1u << i)))
            continue;
        if (!text.empty())
            text += separator;
        text += name(i);
    }
    return text;
}

inline std::string serialize_shortcut(uint32_t buttons) {
    return buttons ? join_shortcut(buttons, "+", [](size_t i) { return button_names[i]; }) : "off";
}

// "L3 + R3", with the D-pad's in the player's language
template <typename Translate>
inline std::string shortcut_label(uint32_t buttons, Translate translate) {
    return join_shortcut(buttons, " + ", [&](size_t i) { return translate(shortcut_labels[i]); });
}

// Whether a shortcut has just been held for long enough
class ShortcutHold {
    bool holding = false;
    uint64_t start = 0;

public:
    bool update(bool held, uint64_t now_ns) {
        if (held && !std::exchange(holding, true))
            start = now_ns;
        holding = held && now_ns - start < shortcut_hold_ns;
        return held && !holding;
    }
};

// A new shortcut: the buttons that are held together, taken once all of them are let go of
class ShortcutPick {
    bool ready = false; // what opened the question is no longer held
    bool pressed = false;

public:
    uint32_t buttons = 0;

    bool update(uint32_t held) {
        if (!ready) {
            ready = held == 0;
            return false;
        }
        if (held) {
            buttons = (pressed ? buttons : 0) | held;
            pressed = true;
            return false;
        }
        return std::exchange(pressed, false) && !has_menu_shortcut();
    }
    bool refused() const { return !pressed && has_menu_shortcut(); }

private:
    bool has_menu_shortcut() const { return (buttons & menu_shortcut) == menu_shortcut; }
};

} // namespace touch_mapping
