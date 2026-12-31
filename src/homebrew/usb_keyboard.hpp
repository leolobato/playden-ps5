#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace playden::homebrew {

// A USB keyboard on the PS5, as libSceKeyboard reports it: a 96-byte state per read.
// Layout (the one prospero-win reads, which PS4/PS5 reimplementations agree on):
// u64 timestamp; 8 bytes; u8 connected (+3); s32 key count; u32 locks; u32 modifiers
// (the USB boot report's bits); u16 USB HID usages[16]; 32 reserved bytes.
inline constexpr std::size_t kKeyboardStateBytes = 96;

struct KeyboardReport {
    bool connected = false;
    std::uint8_t modifiers = 0;  // bit 0 left Ctrl, 1 left Shift, 2 left Alt, 3 left GUI, 4..7 the right ones
    std::vector<std::uint16_t> keys;  // pressed USB HID usages
};

KeyboardReport ParseKeyboardState(const std::uint8_t* state);

// The keyboards the system knows, read as one. A device takes a port for every keyboard it shows the
// system, and a gaming mouse or a combo receiver shows one that never sends a key. Which device gets
// the first port depends on the order they connect in, so the keys can come from any of them.
class KeyboardPorts {
public:
    static constexpr int kPorts = 2;  // the console refuses index 2 and 3 with 0x809b0003 (measured)

    struct System {
        std::function<int(int port)> open;  // a handle, or a negative error
        std::function<int(int handle, std::uint8_t* state)> read;  // 0 when it filled kKeyboardStateBytes
        std::function<void(const std::string& line)> log;
    };

    explicit KeyboardPorts(System system) : system_(std::move(system)) {}

    // Opens the ports that are not open yet, every few seconds. Logs each port's first refusal and its success.
    void Open(std::uint64_t now_us);
    // Every open port's keys together. Logs what a port does (connected, its first key, a failed read)
    // without saying which key, a limited number of times.
    KeyboardReport Read();

private:
    struct Port {
        int handle = -1;
        bool refused = false;
        int read_error = 0;
        bool connected = false, reported = false;  // whether it was logged yet
        bool system_owned = false;
        bool typed = false;
    };
    void Log(int port, const std::string& text);

    System system_;
    std::array<Port, kPorts> ports_;
    std::uint64_t retry_us_ = 0;
    int lines_ = 0;
};

// What a key press does in Playden: text typed into the visible text box, or one of the
// simulation's actions ("done", "backspace", "cross", "up", ...).
struct KeyboardCommand {
    std::string text;
    std::string action;
    bool repeat = false;  // a held key's repeat, not a new press
};

// Turns successive reports into commands: a key acts when it goes down, and a held key repeats
// after a short delay. While a text box is open, printable keys type (US layout); Enter is Done,
// Escape cancels, Backspace deletes and the arrows move the caret. Elsewhere the keys follow the
// desktop build: arrows move, Enter/Space confirm, Escape goes back, Tab/Q/E change section.
class KeyboardInput {
public:
    std::vector<KeyboardCommand> Update(const KeyboardReport& report, bool editing, std::uint64_t now_us);
    // Another owner (the system keyboard) reads the keys: remember which are down, so none of them
    // reads as a new press afterwards, and stop any repeat.
    void Follow(const KeyboardReport& report);

private:
    std::vector<std::uint16_t> held_;
    std::uint16_t repeating_ = 0;
    std::uint64_t next_repeat_us_ = 0;
};

// The command for one key, or an empty command.
KeyboardCommand KeyCommand(std::uint16_t usage, std::uint8_t modifiers, bool editing);

}  // namespace playden::homebrew
