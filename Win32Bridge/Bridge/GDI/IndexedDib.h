#pragma once
#include <algorithm>
#include <cstdint>
#include <cstddef>
#include <limits>
#include <vector>

namespace Win32Bridge { namespace Bridge { namespace MiniGdi {
// The guest sees packed DIB scanlines. MiniGdi draws into BGRA in the same
// physical row order. Compare indices at GDI boundaries so direct writes and
// duplicate palette entries survive without changing the returned pointer.
class IndexedDib final
{
public:
    bool Create(int width, int height, unsigned depth, const std::uint32_t* colors,
                unsigned count, std::uint32_t* pixels)
    {
        if (width <= 0 || height <= 0 || (depth != 1 && depth != 4 && depth != 8) ||
            !pixels || !colors || !count || count > (1u << depth)) return false;
        const auto pitch = ((static_cast<std::size_t>(width) * depth + 31) / 32) * 4;
        if (pitch > (std::numeric_limits<std::size_t>::max)() / height) return false;
        try
        {
            m_bits.assign(pitch * height, 0);
            m_previous = m_bits;
            m_table.assign(1u << depth, 0xff000000u);
        }
        catch (...) { return false; }
        m_width = width;
        m_height = height;
        m_pitch = pitch;
        m_depth = depth;
        SetColors(0, colors, count, pixels);
        return true;
    }

    bool Active() const { return m_depth != 0; }
    std::size_t Pitch() const { return m_pitch; }
    std::uint8_t* Bits() { return m_bits.data(); }
    const std::uint8_t* Bits() const { return m_bits.data(); }
    unsigned Available(unsigned start, unsigned count) const
    {
        const auto size = static_cast<unsigned>(m_table.size());
        return start >= size ? 0 : count > size - start ? size - start : count;
    }
    unsigned GetColors(unsigned start, std::uint32_t* colors, unsigned count) const
    {
        count = Available(start, count);
        for (unsigned i = 0; i < count; ++i) colors[i] = m_table[start + i] & 0x00ffffffu;
        return count;
    }
    // Call Synchronize before replacing an existing table. Reinterpret the
    // original indices with the new colors, without quantizing them again.
    unsigned SetColors(unsigned start, const std::uint32_t* colors, unsigned count, std::uint32_t* pixels)
    {
        count = Available(start, count);
        if (!count) return 0;
        for (unsigned i = 0; i < count; ++i) m_table[start + i] = colors[i] | 0xff000000u;
        Synchronize(pixels, true);
        return count;
    }
    void Synchronize(std::uint32_t* pixels, bool reload = false)
    {
        if (!Active()) return;
        const unsigned mask = (1u << m_depth) - 1;
        const unsigned perByte = 8 / m_depth;
        std::uint32_t lastColor = 0;
        unsigned lastIndex = 0;
        for (int y = 0; y < m_height; ++y)
        {
            const auto offset = m_pitch * y;
            for (int x = 0; x < m_width; ++x, ++pixels)
            {
                const auto pos = offset + x / perByte;
                const auto shift = 8 - m_depth * (1 + x % perByte);
                unsigned index = (m_bits[pos] >> shift) & mask;
                if (!reload && index == ((m_previous[pos] >> shift) & mask) &&
                    (*pixels | 0xff000000u) != m_table[index])
                {
                    const auto desired = *pixels | 0xff000000u;
                    if (desired != lastColor)
                    {
                        lastColor = desired;
                        lastIndex = Nearest(desired);
                    }
                    index = lastIndex;
                    m_bits[pos] = static_cast<std::uint8_t>(
                        (m_bits[pos] & ~(mask << shift)) | (index << shift));
                }
                *pixels = m_table[index];
            }
        }
        std::copy(m_bits.begin(), m_bits.end(), m_previous.begin());
    }

private:
    unsigned Nearest(std::uint32_t color) const
    {
        unsigned best = 0;
        int distance = 3 * 255 * 255 + 1;
        for (unsigned i = 0; i < m_table.size(); ++i)
        {
            int error = 0;
            for (unsigned shift = 0; shift < 24; shift += 8)
            {
                const int delta = static_cast<int>((color >> shift) & 255) -
                    static_cast<int>((m_table[i] >> shift) & 255);
                error += delta * delta;
            }
            if (error < distance) { distance = error; best = i; }
            if (!error) break;
        }
        return best;
    }
    std::vector<std::uint8_t> m_bits, m_previous;
    std::vector<std::uint32_t> m_table;
    std::size_t m_pitch = 0;
    int m_width = 0, m_height = 0;
    unsigned m_depth = 0;
};
}}}
