// tm_forge.h - part of mgpu_host (see AFTER TONE MAP in mgpu_host.cpp).
//
// A compiled shader (a "DXBC" container) changed in eight bytes that mean nothing to Direct3D until the CRC-32 of the
// whole file is a wanted value. The container carries its own checksum over everything after it, so those eight
// bytes cannot be worked out: they are counted through until one fits (about 2^32 tries on average), on a few
// threads, once; the program keeps the result in a file.
//
// Nothing here needs Windows. tm_forge_test.cpp (not part of the program) checks it against real containers.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace tmf
{
// ---- CRC-32 (polynomial 0xEDB88320, as zlib's; this is what RenoDX names a shader by) --------------------------------
inline const uint32_t *CrcTable()
{
    static uint32_t table[256];
    static bool made = false;
    if (!made)
    {
        for (uint32_t i = 0; i < 256u; ++i)
        {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        made = true;
    }
    return table;
}
inline uint32_t Crc32(const uint8_t *p, size_t n)
{
    const uint32_t *t = CrcTable();
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = t[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

// ---- MD5's block step ---------------------------------------------------------------------------------------------------
inline uint32_t Rol(uint32_t v, int s) { return (v << s) | (v >> (32 - s)); }
inline void Md5Block(uint32_t st[4], const uint8_t *block)
{
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391 };
    static const int S[64] = {
        7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
        4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21 };
    uint32_t x[16];
    memcpy(x, block, 64);   // little-endian machines only (x64)
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
    uint32_t next;
    for (int i = 0; i < 16; ++i) { next = b + Rol(a + ((b & c) | (~b & d)) + K[i] + x[i], S[i]); a = d; d = c; c = b; b = next; }
    for (int i = 16; i < 32; ++i) { next = b + Rol(a + ((d & b) | (~d & c)) + K[i] + x[(5 * i + 1) & 15], S[i]); a = d; d = c; c = b; b = next; }
    for (int i = 32; i < 48; ++i) { next = b + Rol(a + (b ^ c ^ d) + K[i] + x[(3 * i + 5) & 15], S[i]); a = d; d = c; c = b; b = next; }
    for (int i = 48; i < 64; ++i) { next = b + Rol(a + (c ^ (b | ~d)) + K[i] + x[(7 * i) & 15], S[i]); a = d; d = c; c = b; b = next; }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
}

// ---- the container's checksum ---------------------------------------------------------------------------------------------
// MD5's block step over bytes 20.. of the file, with an ending of its own instead of MD5's: the bit count goes at the
// start of the last block and (bytes * 2 | 1) at its end. (The same sum Microsoft's open DXIL tools use for the DXIL
// container: DxilHash.cpp, ComputeHashRetail.)
//
// state: MD5's state after the whole blocks before `tail`; tail: the rest of the summed bytes, starting at a multiple
// of 64; total: how many bytes are summed in all.
inline void DxbcSumTail(uint32_t state[4], const uint8_t *tail, size_t tail_len, uint32_t total)
{
    const size_t full = tail_len / 64u, left = tail_len & 63u;
    for (size_t i = 0; i < full; ++i) Md5Block(state, tail + i * 64u);
    const uint8_t *rest = tail + full * 64u;
    const uint32_t bits = total << 3, last = (total << 1) | 1u;
    uint8_t x[64];
    if (left >= 56u)
    {
        memset(x, 0, 64);
        memcpy(x, rest, left);
        x[left] = 0x80;
        Md5Block(state, x);
        memset(x, 0, 64);
        memcpy(x, &bits, 4);
        memcpy(x + 60, &last, 4);
        Md5Block(state, x);
    }
    else
    {
        memset(x, 0, 64);
        memcpy(x, &bits, 4);
        memcpy(x + 4, rest, left);
        x[4 + left] = 0x80;
        memcpy(x + 60, &last, 4);
        Md5Block(state, x);
    }
}
inline void DxbcSum(const uint8_t *file, size_t size, uint8_t out[16])
{
    uint32_t st[4] = { 0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u };
    DxbcSumTail(st, file + 20, size - 20, static_cast<uint32_t>(size - 20));
    memcpy(out, st, 16);
}
// True = `file` looks like a container and its stored checksum is right.
inline bool DxbcOk(const uint8_t *file, size_t size)
{
    if (size < 36 || memcmp(file, "DXBC", 4) != 0) return false;
    uint32_t stored_size = 0;
    memcpy(&stored_size, file + 24, 4);
    if (stored_size != size) return false;
    uint8_t sum[16];
    DxbcSum(file, size, sum);
    return memcmp(sum, file + 4, 16) == 0;
}
inline void DxbcSeal(std::vector<uint8_t> &file)
{
    if (file.size() >= 36) DxbcSum(file.data(), file.size(), file.data() + 4);
}

// ---- where the eight bytes go --------------------------------------------------------------------------------------------
// A: a part of private data ("PRIV", 16 bytes) added at the end, as D3DSetBlobPart adds one. The eight bytes are its
//    first half. Empty = `in` is not a container this understands.
inline std::vector<uint8_t> WithPrivatePart(const std::vector<uint8_t> &in, size_t *counter_at)
{
    if (in.size() < 36 || memcmp(in.data(), "DXBC", 4) != 0) return {};
    uint32_t size = 0, count = 0;
    memcpy(&size, in.data() + 24, 4);
    memcpy(&count, in.data() + 28, 4);
    if (size != in.size() || count == 0u || count > 64u || 32u + 4u * count > size) return {};
    const size_t table_end = 32u + 4u * count;
    std::vector<uint8_t> out;
    out.reserve(in.size() + 28u);
    out.insert(out.end(), in.begin(), in.begin() + table_end);
    const uint32_t new_at = size + 4u;
    out.insert(out.end(), reinterpret_cast<const uint8_t *>(&new_at), reinterpret_cast<const uint8_t *>(&new_at) + 4);
    out.insert(out.end(), in.begin() + table_end, in.end());
    static const uint8_t part[24] = { 'P', 'R', 'I', 'V', 16, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 'm', 'g', 'p', 'u', 'h', 'o', 's', 't' };
    out.insert(out.end(), part, part + 24);
    for (uint32_t i = 0; i < count; ++i)
    {
        uint32_t at = 0;
        memcpy(&at, out.data() + 32u + 4u * i, 4);
        at += 4u;
        memcpy(out.data() + 32u + 4u * i, &at, 4);
    }
    const uint32_t new_size = static_cast<uint32_t>(out.size()), new_count = count + 1u;
    memcpy(out.data() + 24, &new_size, 4);
    memcpy(out.data() + 28, &new_count, 4);
    *counter_at = out.size() - 16u;
    return out;
}
// B: eight letters of the compiler's name, which sits in every compiled shader and is only ever shown to people.
//    0 = not found.
inline size_t InCompilerName(const std::vector<uint8_t> &in)
{
    static const char name[] = "Microsoft (R) HLSL Shader Compiler";
    const size_t n = sizeof name - 1;
    if (in.size() < n + 20) return 0;
    for (size_t i = 20; i + n <= in.size(); ++i)
        if (memcmp(in.data() + i, name, n) == 0) return i + 14u;   // "HLSL Sha"
    return 0;
}

// ---- the count -----------------------------------------------------------------------------------------------------------
struct Forge
{
    std::vector<uint8_t> file;          // the container; its checksum and the eight bytes are filled in per try
    size_t at = 0;                      // where the eight bytes are
    uint32_t want = 0, mask = 0xFFFFFFFFu;   // the CRC wanted (mask: the test's shortcut)
    std::atomic<bool> stop{ false }, found{ false };
    std::atomic<unsigned long long> tried{ 0 };
    std::vector<std::thread> threads;
    std::mutex lock;
    std::vector<uint8_t> result;        // read it after found
    void (*on_thread)() = nullptr;      // called first on each thread (the program lowers their priority there)

    ~Forge() { end(); }
    void end()
    {
        stop = true;
        for (auto &t : threads) if (t.joinable()) t.join();
        threads.clear();
    }
    bool start(std::vector<uint8_t> container, size_t counter_at, uint32_t want_crc, unsigned thread_count)
    {
        end();
        if (container.size() < 64 || counter_at < 20 || counter_at + 8 > container.size()) return false;
        file = std::move(container);
        at = counter_at;
        want = want_crc;
        memset(file.data() + 4, 0, 16);
        memset(file.data() + at, 0, 8);
        stop = false; found = false; tried = 0;
        if (thread_count == 0u) thread_count = 1u;
        for (unsigned t = 0; t < thread_count; ++t) threads.emplace_back([this, t, thread_count] { run(t, thread_count); });
        return true;
    }
    void run(unsigned index, unsigned step)
    {
        if (on_thread != nullptr) on_thread();
        const size_t size = file.size();
        // The CRC is linear: the file's CRC is the CRC of the file with those 24 bytes at zero, XOR what each of the
        // 24 adds, which depends only on its place and value.
        const uint32_t crc_zeroed = Crc32(file.data(), size);
        std::vector<uint8_t> zeros(size, 0);
        const uint32_t crc_zeros = Crc32(zeros.data(), size);
        static thread_local uint32_t add[24][256];
        for (int b = 0; b < 24; ++b)
        {
            const size_t place = b < 16 ? 4u + static_cast<size_t>(b) : at + static_cast<size_t>(b - 16);
            for (int v = 0; v < 256; ++v)
            {
                zeros[place] = static_cast<uint8_t>(v);
                add[b][v] = Crc32(zeros.data(), size) ^ crc_zeros;
            }
            zeros[place] = 0;
        }
        // The checksum: MD5's state up to the block the eight bytes are in is the same for every try.
        const uint8_t *summed = file.data() + 20;
        const size_t summed_len = size - 20, s = at - 20, first = (s / 64u) * 64u;
        uint32_t state0[4] = { 0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u };
        for (size_t i = 0; i < first; i += 64u) Md5Block(state0, summed + i);
        std::vector<uint8_t> tail(summed + first, summed + summed_len);
        const size_t in_tail = s - first;
        unsigned long long n = index;
        unsigned since = 0;
        for (;;)
        {
            memcpy(tail.data() + in_tail, &n, 8);
            uint32_t st[4] = { state0[0], state0[1], state0[2], state0[3] };
            DxbcSumTail(st, tail.data(), tail.size(), static_cast<uint32_t>(summed_len));
            uint8_t sum[16];
            memcpy(sum, st, 16);
            uint32_t crc = crc_zeroed;
            for (int b = 0; b < 16; ++b) crc ^= add[b][sum[b]];
            for (int b = 0; b < 8; ++b) crc ^= add[16 + b][static_cast<uint8_t>(n >> (8 * b))];
            if (((crc ^ want) & mask) == 0u)
            {
                std::vector<uint8_t> out = file;
                memcpy(out.data() + at, &n, 8);
                memcpy(out.data() + 4, sum, 16);
                // said twice: the long way must agree before anything is used
                if (((Crc32(out.data(), out.size()) ^ want) & mask) == 0u && DxbcOk(out.data(), out.size()))
                {
                    std::lock_guard<std::mutex> hold(lock);
                    if (!found) { result = std::move(out); found = true; }
                    stop = true;
                    return;
                }
            }
            n += step;
            if (++since == 16384u)
            {
                tried += since;
                since = 0;
                if (stop) return;
            }
        }
    }
};
}   // namespace tmf
