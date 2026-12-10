#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace ledgerline {

// Compact SHA-256. Used to hash the canonical event stream so a replay is a
// byte-identical checksum, not a diff of printer output.
class Sha256 {
public:
    Sha256() noexcept { reset(); }

    void update(const std::uint8_t* data, std::size_t len) noexcept {
        bits_ += static_cast<std::uint64_t>(len) * 8u;
        while (len > 0) {
            const std::size_t room = 64u - n_;
            const std::size_t take = len < room ? len : room;
            std::memcpy(buf_ + n_, data, take);
            n_ += take;
            data += take;
            len -= take;
            if (n_ == 64u) {
                transform(buf_);
                n_ = 0;
            }
        }
    }

    void update(std::string_view text) noexcept {
        update(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    }

    [[nodiscard]] std::array<std::uint8_t, 32> digest() const noexcept {
        Sha256 copy = *this;
        const std::uint64_t bitLen = copy.bits_;
        copy.buf_[copy.n_++] = 0x80u;
        if (copy.n_ > 56u) {
            while (copy.n_ < 64u) {
                copy.buf_[copy.n_++] = 0;
            }
            copy.transform(copy.buf_);
            copy.n_ = 0;
        }
        while (copy.n_ < 56u) {
            copy.buf_[copy.n_++] = 0;
        }
        for (int shift = 56; shift >= 0; shift -= 8) {
            copy.buf_[copy.n_++] = static_cast<std::uint8_t>(bitLen >> shift);
        }
        copy.transform(copy.buf_);

        std::array<std::uint8_t, 32> out{};
        for (int i = 0; i < 8; ++i) {
            out[static_cast<std::size_t>(i * 4 + 0)] = static_cast<std::uint8_t>(copy.h_[i] >> 24);
            out[static_cast<std::size_t>(i * 4 + 1)] = static_cast<std::uint8_t>(copy.h_[i] >> 16);
            out[static_cast<std::size_t>(i * 4 + 2)] = static_cast<std::uint8_t>(copy.h_[i] >> 8);
            out[static_cast<std::size_t>(i * 4 + 3)] = static_cast<std::uint8_t>(copy.h_[i]);
        }
        return out;
    }

    [[nodiscard]] std::string hex() const {
        constexpr char kDigits[] = "0123456789abcdef";
        const auto bytes = digest();
        std::string out(64, '0');
        for (std::size_t i = 0; i < bytes.size(); ++i) {
            out[i * 2u] = kDigits[bytes[i] >> 4];
            out[i * 2u + 1u] = kDigits[bytes[i] & 0x0fu];
        }
        return out;
    }

private:
    void reset() noexcept {
        h_[0] = 0x6a09e667u;
        h_[1] = 0xbb67ae85u;
        h_[2] = 0x3c6ef372u;
        h_[3] = 0xa54ff53au;
        h_[4] = 0x510e527fu;
        h_[5] = 0x9b05688cu;
        h_[6] = 0x1f83d9abu;
        h_[7] = 0x5be0cd19u;
        bits_ = 0;
        n_ = 0;
    }

    void transform(const std::uint8_t block[64]) noexcept {
        static constexpr std::uint32_t k[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
            0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
            0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
            0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
            0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
            0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
            0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
            0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
            0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

        auto rotr = [](std::uint32_t x, std::uint32_t n) { return (x >> n) | (x << (32u - n)); };
        std::uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<std::uint32_t>(block[i * 4]) << 24) |
                   (static_cast<std::uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<std::uint32_t>(block[i * 4 + 2]) << 8) |
                   static_cast<std::uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        std::uint32_t a = h_[0];
        std::uint32_t b = h_[1];
        std::uint32_t c = h_[2];
        std::uint32_t d = h_[3];
        std::uint32_t e = h_[4];
        std::uint32_t f = h_[5];
        std::uint32_t g = h_[6];
        std::uint32_t hh = h_[7];
        for (int i = 0; i < 64; ++i) {
            const std::uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const std::uint32_t ch = (e & f) ^ ((~e) & g);
            const std::uint32_t t1 = hh + S1 + ch + k[i] + w[i];
            const std::uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t t2 = S0 + maj;
            hh = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        h_[0] += a;
        h_[1] += b;
        h_[2] += c;
        h_[3] += d;
        h_[4] += e;
        h_[5] += f;
        h_[6] += g;
        h_[7] += hh;
    }

    std::uint64_t bits_ = 0;
    std::uint32_t h_[8]{};
    std::uint8_t buf_[64]{};
    std::size_t n_ = 0;
};

}  // namespace ledgerline
