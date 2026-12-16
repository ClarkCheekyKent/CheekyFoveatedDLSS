#pragma once
// Unpacks one LZMA2 stream, as 7z archives hold them, whose unpacked size is
// known. The output is also the dictionary, so all of it stays in memory.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <stdexcept>
#include <utility>

namespace cheeky::companion {
class Lzma2 {
public:
    // Throws when the stream is damaged or does not fill the output exactly.
    static void unpack(std::span<const std::uint8_t> packed, std::span<std::uint8_t> out) {
        const auto decoder = std::make_unique<Lzma2>();
        decoder->in_ = packed.data(); decoder->end_ = packed.data() + packed.size(); decoder->out_ = out.data();
        decoder->run(out.size());
    }

private:
    using Probability = std::uint16_t;
    static constexpr unsigned states = 12, positions = 16;
    struct Length { std::array<Probability, 2> choice; Probability low[positions][8], middle[positions][8], high[256]; };
    struct Model {
        Probability match[states][positions], repeat[states], repeat0[states], repeat1[states], repeat2[states], repeat0_long[states][positions];
        Probability slot[4][64], distance[115], align[16];
        Length length, repeat_length;
        Probability literal[0x300 << 4];
    };

    static void check(bool fine) { if (!fine) throw std::runtime_error("The packed data is damaged"); }
    std::uint8_t byte() { check(in_ != end_); return *in_++; }
    std::size_t size16() { const auto high = byte(); return (std::size_t{high} << 8 | byte()) + 1; }

    // ---- Range decoder ----
    void normalize() { if (range_ < 1U << 24) { range_ <<= 8; code_ = code_ << 8 | byte(); } }
    unsigned bit(Probability& p) {
        normalize();
        const auto bound = (range_ >> 11) * p;
        if (code_ < bound) { range_ = bound; p = static_cast<Probability>(p + ((2048 - p) >> 5)); return 0; }
        range_ -= bound; code_ -= bound; p = static_cast<Probability>(p - (p >> 5));
        return 1;
    }
    unsigned tree(Probability* p, unsigned bits) {
        unsigned symbol = 1;
        for (unsigned i = 0; i < bits; ++i) symbol = symbol << 1 | bit(p[symbol]);
        return symbol - (1U << bits);
    }
    unsigned reverse_tree(Probability* p, unsigned bits) {
        unsigned symbol = 1, value = 0;
        for (unsigned i = 0; i < bits; ++i) { const auto b = bit(p[symbol]); symbol = symbol << 1 | b; value |= b << i; }
        return value;
    }
    unsigned direct(unsigned bits) {
        unsigned value = 0;
        while (bits--) { normalize(); range_ >>= 1; const bool one = code_ >= range_; if (one) code_ -= range_; value = value << 1 | unsigned{one}; }
        return value;
    }

    // ---- LZMA ----
    void reset_state() {
        auto* const all = reinterpret_cast<Probability*>(&model_);
        std::fill_n(all, sizeof(model_) / sizeof(Probability), Probability{1024});
        state_ = 0;
        distances_ = {};
    }
    unsigned length(Length& l, unsigned position) {
        if (!bit(l.choice[0])) return 2 + tree(l.low[position], 3);
        if (!bit(l.choice[1])) return 10 + tree(l.middle[position], 3);
        return 18 + tree(l.high, 8);
    }
    void literal() {
        const auto done = at_ - start_;
        const unsigned previous = done ? out_[at_ - 1] : 0;
        auto* const p = model_.literal + 0x300 * (((done & ((1U << lp_) - 1)) << lc_) + (previous >> (8 - lc_)));
        unsigned symbol = 1;
        if (state_ >= 7) {
            check(distances_[0] < done);
            unsigned matched = out_[at_ - distances_[0] - 1];
            while (symbol < 0x100) {
                const unsigned expected = matched >> 7 & 1, got = bit(p[((1 + expected) << 8) + symbol]);
                matched <<= 1;
                symbol = symbol << 1 | got;
                if (expected != got) break;
            }
        }
        while (symbol < 0x100) symbol = symbol << 1 | bit(p[symbol]);
        out_[at_++] = static_cast<std::uint8_t>(symbol);
        state_ = state_ < 4 ? 0 : state_ < 10 ? state_ - 3 : state_ - 6;
    }
    void copy(std::size_t count, std::size_t limit) {
        check(distances_[0] < at_ - start_ && count <= limit - at_);
        const auto back = std::size_t{distances_[0]} + 1;
        for (; count; --count, ++at_) out_[at_] = out_[at_ - back];
    }
    void chunk(std::size_t limit) {
        check(byte() == 0);
        range_ = ~0U; code_ = 0;
        for (int i = 0; i < 4; ++i) code_ = code_ << 8 | byte();
        while (at_ < limit) {
            const auto position = static_cast<unsigned>((at_ - start_) & ((1U << pb_) - 1));
            if (!bit(model_.match[state_][position])) { literal(); continue; }
            auto& d = distances_;
            if (!bit(model_.repeat[state_])) {
                const auto count = length(model_.length, position);
                const unsigned slot = tree(model_.slot[std::min(count - 2, 3U)], 6);
                unsigned distance = slot;
                if (slot >= 4) {
                    const unsigned bits = (slot >> 1) - 1;
                    distance = (2 | (slot & 1)) << bits;
                    if (slot < 14) distance += reverse_tree(model_.distance + distance - slot, bits);
                    else { distance += direct(bits - 4) << 4; distance += reverse_tree(model_.align, 4); }
                }
                d = {distance, d[0], d[1], d[2]};
                state_ = state_ < 7 ? 7 : 10;
                copy(count, limit);
                continue;
            }
            if (!bit(model_.repeat0[state_])) {
                if (!bit(model_.repeat0_long[state_][position])) { state_ = state_ < 7 ? 9 : 11; copy(1, limit); continue; }
            } else {
                const unsigned which = !bit(model_.repeat1[state_]) ? 1 : !bit(model_.repeat2[state_]) ? 2 : 3;
                std::rotate(d.begin(), d.begin() + which, d.begin() + which + 1);
            }
            const auto count = length(model_.repeat_length, position);
            state_ = state_ < 7 ? 8 : 11;
            copy(count, limit);
        }
    }

    // ---- LZMA2 ----
    void run(std::size_t total) {
        bool dictionary{}, properties{}, state{};
        for (;;) {
            const unsigned control = byte();
            if (!control) { check(at_ == total); return; }
            if (control < 0x80) { // Stored as it is.
                check(control <= 2 && (control == 1 || dictionary));
                if (control == 1) { start_ = at_; dictionary = true; properties = false; }
                state = false;
                const auto count = size16();
                check(count <= total - at_ && count <= static_cast<std::size_t>(end_ - in_));
                std::memcpy(out_ + at_, in_, count);
                at_ += count; in_ += count;
                continue;
            }
            const unsigned reset = control >> 5 & 3;
            const auto count = (std::size_t{control & 31U} << 16) + size16(), packed = size16();
            if (reset == 3) { start_ = at_; dictionary = true; }
            if (reset >= 2) {
                unsigned value = byte();
                check(value < 9 * 5 * 5);
                lc_ = value % 9; value /= 9; lp_ = value % 5; pb_ = value / 5;
                check(lc_ + lp_ <= 4);
                properties = true;
            }
            if (reset) { reset_state(); state = true; }
            check(dictionary && properties && state && count <= total - at_ && packed <= static_cast<std::size_t>(end_ - in_));
            const auto next = in_ + packed, whole = std::exchange(end_, next);
            chunk(at_ + count);
            in_ = next; end_ = whole;
        }
    }

    const std::uint8_t *in_{}, *end_{};
    std::uint8_t* out_{};
    std::size_t at_{}, start_{}; // Written so far; where the dictionary starts.
    std::uint32_t range_{}, code_{};
    unsigned state_{}, lc_{}, lp_{}, pb_{};
    std::array<std::uint32_t, 4> distances_{};
    Model model_{};
};
}
