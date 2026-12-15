// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <sstream>
#include <string>
#include <type_traits>
#include <vector>

namespace studio {
constexpr size_t maxBytes = 8 * 1024 * 1024, maxEvents = 100000, maxReport = 8192;
constexpr unsigned seconds = 30;
enum Stream { Read, Raw, State, Streams };
inline constexpr const char* names[] = {"HID ReadFile", "Raw Input", "DirectInput states"};
struct Event {
    unsigned us;
    Stream api;
    std::string hex;
};
struct Trace {
    std::string key, layout, objects;
    bool wine = false, full = false, removed = false;
    unsigned elapsed = 0;
    std::array<unsigned, Streams> errors{}, counts{};
    std::vector<Event> events;
    size_t bytes = 0;
    bool add(unsigned us, Stream api, const unsigned char* data, size_t n) {
        if (full || api >= Streams || !n || n > maxReport || bytes + n > maxBytes ||
            events.size() >= maxEvents || us > seconds * 1000000) {
            full = true;
            return false;
        }
        static constexpr char digit[] = "0123456789ABCDEF";
        std::string hex(n * 2, '0');
        for (size_t i = 0; i < n; ++i) {
            hex[2 * i] = digit[data[i] >> 4];
            hex[2 * i + 1] = digit[data[i] & 15];
        }
        events.push_back({us, api, std::move(hex)});
        bytes += n;
        counts[api]++;
        return true;
    }
};
inline std::string summary(const Trace& t) {
    std::ostringstream o;
    o << "Playden USB Studio 1  /  " << (t.wine ? "Wine" : "Windows") << "  /  " << t.elapsed / 1000
      << " ms\r\n"
      << "VID:PID / usage page:usage   " << t.key << "\r\n";
    for (unsigned i = 0; i < Streams; i++) {
        o << names[i] << ": " << t.counts[i];
        if (t.errors[i])
            o << "  error 0x" << std::hex << t.errors[i] << std::dec;
        else if (!t.counts[i])
            o << "  no observations";
        if (i != State && t.counts[i] > 1) {
            std::vector<unsigned> gaps;
            unsigned last = 0;
            bool first = true;
            for (auto& e : t.events)
                if (e.api == i) {
                    if (!first)
                        gaps.push_back(e.us - last);
                    last = e.us;
                    first = false;
                }
            std::sort(gaps.begin(), gaps.end());
            o << "  p99 / max gap (us) " << gaps[(gaps.size() * 99 - 1) / 100] << " / " << gaps.back();
        }
        o << "\r\n";
    }
    if (t.full)
        o << "Capture limit reached. Incomplete.\r\n";
    if (t.removed)
        o << "Device removed.\r\n";
    if (t.layout != "-" && t.layout.size() >= 24) {
        auto word = [&](size_t offset) {
            unsigned n = 0;
            std::istringstream(t.layout.substr(offset, 4)) >> std::hex >> n;
            return n;
        };
        o << "Report lengths (bytes)   Input " << word(0) << "   Output " << word(5) << "   Feature "
          << word(10) << "\r\n";
        o << "Input capability entries   Buttons " << word(15) << "   Values " << word(20) << "\r\n";
    }
    o << "Layout (hex)  " << t.layout << "\r\nDirectInput offsets and usages  " << t.objects << "\r\n";
    return o.str();
}
inline std::string encode(const Trace& t) {
    std::ostringstream o;
    o << "PUSB1 " << t.wine << ' ' << t.key << ' ' << t.layout << ' ' << t.objects << ' ' << t.elapsed << ' '
      << t.full << ' ' << t.removed;
    for (auto e : t.errors)
        o << ' ' << e;
    o << ' ' << t.events.size() << '\n';
    for (auto& e : t.events)
        o << e.us << ' ' << e.api << ' ' << e.hex << '\n';
    return o.str();
}
inline bool decode(const std::string& data, Trace& result) {
    if (data.size() > 20 * 1024 * 1024)
        return false;
    std::istringstream in(data);
    Trace t;
    std::string magic;
    unsigned n;
    if (!(in >> magic >> t.wine >> t.key >> t.layout >> t.objects >> t.elapsed >> t.full >> t.removed) ||
        magic != "PUSB1" || t.elapsed > seconds * 1000000 || t.key.size() != 19 || t.layout.size() > 65536 ||
        t.objects.size() > 16384)
        return false;
    for (size_t i = 0; i < t.key.size(); i++) {
        const char c = t.key[i];
        if ((i % 5 == 4) ? c != ':' : !((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F')))
            return false;
    }
    for (auto* s : {&t.key, &t.layout, &t.objects})
        if (s->find_first_not_of("0123456789ABCDEF:,-") != std::string::npos)
            return false;
    for (auto& e : t.errors)
        if (!(in >> e))
            return false;
    if (!(in >> n) || n > maxEvents)
        return false;
    unsigned prev = 0;
    for (unsigned i = 0; i < n; i++) {
        unsigned time, api;
        std::string hex;
        if (!(in >> time >> api >> hex) || time < prev || time > t.elapsed || api >= Streams ||
            hex.size() % 2 || hex.size() > maxReport * 2 ||
            hex.find_first_not_of("0123456789ABCDEF") != std::string::npos)
            return false;
        prev = time;
        t.bytes += hex.size() / 2;
        if (t.bytes > maxBytes)
            return false;
        t.events.push_back({time, Stream(api), std::move(hex)});
        ++t.counts[api];
    }
    if (!(in >> std::ws).eof() || encode(t) != data)
        return false;
    result = std::move(t);
    return true;
}
enum class Verdict { Match = 0, Difference = 1, Inconclusive = 3 };
inline std::string compare(const Trace& a, const Trace& b, Verdict& verdict) {
    verdict = Verdict::Inconclusive;
    if (a.key != b.key)
        return "Inconclusive. Different identity or usage.\r\n";
    if (a.layout == "-" || b.layout == "-")
        return "Inconclusive. Layout unavailable.\r\n";
    if (a.layout != b.layout) {
        verdict = Verdict::Difference;
        return "Layout differs. Compare capabilities before comparing reports.\r\n";
    }
    std::ostringstream out;
    out << "Strict API buffer comparison / " << a.key << "\r\n";
    for (unsigned i = 0; i < Streams; i++) {
        out << names[i] << "  " << a.counts[i] << " / " << b.counts[i] << "  ";
        if (a.full || b.full || a.errors[i] || b.errors[i] || !a.counts[i] || !b.counts[i] ||
            (i == State && (a.objects == "-" || a.objects != b.objects))) {
            out << "Inconclusive\r\n";
            continue;
        }
        size_t j = 0, k = 0, index = 1;
        while (true) {
            while (j < a.events.size() && a.events[j].api != i)
                j++;
            while (k < b.events.size() && b.events[k].api != i)
                k++;
            if (j == a.events.size() && k == b.events.size()) {
                if (verdict == Verdict::Inconclusive)
                    verdict = Verdict::Match;
                out << "Identical sequence\r\n";
                break;
            }
            if (j == a.events.size() || k == b.events.size() || a.events[j].hex != b.events[k].hex) {
                verdict = Verdict::Difference;
                out << "First difference at " << index << "\r\n";
                break;
            }
            ++j;
            ++k;
            ++index;
        }
    }
    return out.str();
}
inline std::string compare(const Trace& a, const Trace& b) {
    Verdict result;
    return compare(a, b, result);
}
} // namespace studio
