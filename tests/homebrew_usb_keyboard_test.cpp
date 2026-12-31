#include "homebrew/usb_keyboard.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#define CHECK(cond)                                                                     \
  do {                                                                                  \
    if (!(cond)) {                                                                      \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);     \
      std::exit(1);                                                                     \
    }                                                                                   \
  } while (0)

using namespace playden::homebrew;

namespace {

KeyboardReport Keys(std::initializer_list<std::uint16_t> keys, std::uint8_t modifiers = 0) {
    KeyboardReport report;
    report.connected = true;
    report.modifiers = modifiers;
    report.keys = keys;
    return report;
}

std::string Typed(const std::vector<KeyboardCommand>& commands) {
    std::string text;
    for (const auto& command : commands) text += command.text.empty() ? "<" + command.action + ">" : command.text;
    return text;
}

// The system's keyboard ports: which ones it opens, and each one's state.
struct FakePorts {
    std::array<int, KeyboardPorts::kPorts> open_result{10, -5};
    std::array<int, KeyboardPorts::kPorts> read_result{};
    std::array<int, KeyboardPorts::kPorts> opens{};
    std::array<std::array<std::uint8_t, kKeyboardStateBytes>, KeyboardPorts::kPorts> states{};
    std::vector<std::string> lines;

    void Set(int port, std::initializer_list<std::uint16_t> keys, std::uint8_t modifiers = 0) {
        auto& state = states[port];
        state = {};
        state[16] = 1;
        const auto count = static_cast<std::int32_t>(keys.size());
        std::memcpy(state.data() + 20, &count, 4);
        state[28] = modifiers;
        std::memcpy(state.data() + 32, keys.begin(), keys.size() * 2);
    }
    KeyboardPorts::System System() {
        return {[this](int port) { ++opens[port]; return open_result[port]; },
                [this](int handle, std::uint8_t* state) {
                    std::memcpy(state, states[handle - 10].data(), kKeyboardStateBytes);
                    return read_result[handle - 10];
                },
                [this](const std::string& line) { lines.push_back(line); }};
    }
    int Count(const std::string& line) const {
        return static_cast<int>(std::count(lines.begin(), lines.end(), line));
    }
};

void TestPorts() {
    FakePorts fake;
    KeyboardPorts ports(fake.System());
    CHECK(!ports.Read().connected);
    ports.Open(1);
    CHECK(fake.Count("keyboard port 0 open=0x0000000a") == 1 && fake.Count("keyboard port 1 open=0xfffffffb") == 1);

    // A refused port is tried again every few seconds, quietly; an open one is left alone.
    ports.Open(2000000);
    CHECK(fake.opens[1] == 1);
    ports.Open(3000001);
    CHECK(fake.opens[1] == 2 && fake.opens[0] == 1 && fake.Count("keyboard port 1 open=0xfffffffb") == 1);
    fake.open_result[1] = 11;
    ports.Open(6000001);
    CHECK(fake.Count("keyboard port 1 open=0x0000000b") == 1);

    // A port with no keyboard on it says so, once.
    ports.Read();
    ports.Read();
    CHECK(fake.Count("keyboard port 0 not connected") == 1 && fake.Count("keyboard port 1 not connected") == 1);

    // A mouse's silent keyboard on the first port does not hide the real one on the second.
    fake.Set(0, {});
    fake.Set(1, {0x04}, 0x02);
    auto report = ports.Read();
    CHECK(report.connected && report.modifiers == 0x02 && report.keys == std::vector<std::uint16_t>{0x04});
    CHECK(fake.Count("keyboard port 0 connected") == 1 && fake.Count("keyboard port 0 first key") == 0);
    CHECK(fake.Count("keyboard port 1 first key") == 1);

    // Keys and modifiers of both ports together; the same key on both is one key.
    fake.Set(0, {0x04, 0x05}, 0x01);
    report = ports.Read();
    CHECK(report.modifiers == 0x03 && (report.keys == std::vector<std::uint16_t>{0x04, 0x05}));

    // A port that disconnects or can't be read doesn't hold its keys or take the other port's.
    fake.states[0][16] = 0;
    CHECK(ports.Read().keys == std::vector<std::uint16_t>{0x04} && ports.Read().modifiers == 0x02);
    fake.Set(0, {0x06});
    fake.read_result[0] = -7;
    CHECK(ports.Read().keys == std::vector<std::uint16_t>{0x04});
    ports.Read();
    CHECK(fake.Count("keyboard port 0 read=0xfffffff9") == 1);

    // A device that keeps dropping out does not fill the log.
    for (int i = 0; i < 200; ++i) {
        fake.states[1][16] = static_cast<std::uint8_t>(i % 2);
        ports.Read();
    }
    CHECK(fake.lines.size() <= 40);
}

}  // namespace

int main() {
    TestPorts();
    // The 96-byte state: connected at 16, key count at 20, modifiers at 28, usages from 32.
    std::uint8_t state[kKeyboardStateBytes] = {};
    CHECK(!ParseKeyboardState(state).connected);
    state[16] = 1;
    const std::int32_t count = 3;
    std::memcpy(state + 20, &count, 4);
    state[28] = 0x02;
    const std::uint16_t usages[] = {0x04, 0x01, 0x1e};  // a, a rollover error code, 1
    std::memcpy(state + 32, usages, sizeof(usages));
    auto report = ParseKeyboardState(state);
    CHECK(report.connected && report.modifiers == 0x02 && (report.keys == std::vector<std::uint16_t>{0x04, 0x1e}));
    const std::int32_t too_many = 99;
    std::memcpy(state + 20, &too_many, 4);
    CHECK(ParseKeyboardState(state).keys.size() <= 16);

    // In a text box: letters with Shift, digits and symbols type; Enter is Done.
    KeyboardInput input;
    std::uint64_t now = 1000000;
    std::string typed;
    for (const auto& [key, modifiers] : std::initializer_list<std::pair<std::uint16_t, std::uint8_t>>{
             {0x04, 0x02}, {0x05, 0}, {0x2d, 0}, {0x1e, 0x20}, {0x2c, 0}, {0x38, 0}}) {
        typed += Typed(input.Update(Keys({key}, modifiers), true, now += 20000));
        typed += Typed(input.Update(Keys({}), true, now += 20000));
    }
    CHECK(typed == "Ab-! /");
    CHECK(Typed(input.Update(Keys({0x2a}), true, now += 20000)) == "<backspace>");
    CHECK(Typed(input.Update(Keys({0x50, 0x2a}), true, now += 20000)) == "<caret-left>");
    CHECK(Typed(input.Update(Keys({}), true, now += 20000)).empty());
    CHECK(Typed(input.Update(Keys({0x28}), true, now += 20000)) == "<done>");
    CHECK(Typed(input.Update(Keys({}), true, now += 20000)).empty());
    CHECK(Typed(input.Update(Keys({0x29}), true, now += 20000)) == "<circle>");
    // Ctrl with a letter types nothing.
    CHECK(Typed(input.Update(Keys({0x06}, 0x01), true, now += 20000)).empty());
    CHECK(Typed(input.Update(Keys({}), true, now += 20000)).empty());

    // A held arrow's repeats say they are repeats, so a side menu stops at its ends.
    {
        const auto first = input.Update(Keys({0x51}), false, now += 20000);
        CHECK(first.size() == 1 && first[0].action == "down" && !first[0].repeat);
        const auto held = input.Update(Keys({0x51}), false, now += 500000);
        CHECK(held.size() == 1 && held[0].action == "down" && held[0].repeat);
        CHECK(input.Update(Keys({}), false, now += 20000).empty());
    }

    // A held key repeats after a delay; Enter does not.
    CHECK(Typed(input.Update(Keys({0x07}), true, now += 20000)) == "d");
    CHECK(Typed(input.Update(Keys({0x07}), true, now += 100000)).empty());
    CHECK(Typed(input.Update(Keys({0x07}), true, now += 400000)) == "d");
    CHECK(Typed(input.Update(Keys({0x07}), true, now += 50000)) == "d");
    CHECK(Typed(input.Update(Keys({}), true, now += 50000)).empty());
    CHECK(Typed(input.Update(Keys({0x28}), true, now += 20000)) == "<done>");
    CHECK(Typed(input.Update(Keys({0x28}), true, now += 1000000)).empty());
    CHECK(Typed(input.Update(Keys({}), true, now += 20000)).empty());

    // Keys the system keyboard read: Enter held when it closes is not a new press, and a held
    // letter does not keep repeating.
    CHECK(Typed(input.Update(Keys({0x07}), true, now += 20000)) == "d");
    input.Follow(Keys({0x07, 0x28}));
    CHECK(Typed(input.Update(Keys({0x07, 0x28}), false, now += 1000000)).empty());
    CHECK(Typed(input.Update(Keys({}), false, now += 20000)).empty());
    CHECK(Typed(input.Update(Keys({0x28}), false, now += 20000)) == "<cross>");
    CHECK(Typed(input.Update(Keys({}), false, now += 20000)).empty());

    // Elsewhere the keys move around Playden, as in the desktop build.
    CHECK(Typed(input.Update(Keys({0x51}), false, now += 20000)) == "<down>");
    CHECK(Typed(input.Update(Keys({}), false, now += 20000)).empty());
    CHECK(Typed(input.Update(Keys({0x28}), false, now += 20000)) == "<cross>");
    CHECK(Typed(input.Update(Keys({}), false, now += 20000)).empty());
    CHECK(Typed(input.Update(Keys({0x2b}, 0x02), false, now += 20000)) == "<l1>");
    CHECK(Typed(input.Update(Keys({}), false, now += 20000)).empty());
    CHECK(Typed(input.Update(Keys({0x16}), false, now += 20000)) == "<search>");
    // Unplugged: nothing is held any more.
    CHECK(Typed(input.Update(KeyboardReport{}, false, now += 20000)).empty());

    std::puts("usb keyboard tests passed");
}
