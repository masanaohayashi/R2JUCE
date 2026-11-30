#include "R2WrdFile.h"

#include "R2SequenceFile.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace r2juce::wrd
{
namespace
{
constexpr std::size_t maximumWrdFileSize = 8 * 1024 * 1024;
constexpr std::size_t maximumMagFileSize = 64 * 1024 * 1024;
constexpr std::size_t maximumDecodedMagBytes = 64 * 1024 * 1024;

using GraphicsPalette = std::array<std::uint16_t, 16>;   // 0xRGB, 4 bits a channel

/** A decoded MAG: palette indices, where the header places it, and its own palette. */
struct MagImage
{
    int originX = 0;
    int originY = 0;
    int width = 0;    // from the 8-pixel column the origin is in
    int height = 0;
    std::vector<std::uint8_t> pixels;
    GraphicsPalette palette {};
};


struct WrdToken
{
    bool command = false;
    std::string name;
    std::string arguments;
    std::string text;
    bool continuing = false;
};

struct TextCell
{
    std::string bytes { " " };
    std::uint8_t colour = 23;
};

struct TextScreen
{
    std::array<TextCell, WrdDisplayFrame::columns * WrdDisplayFrame::rows> cells;
    int x = 1;
    int y = 1;
    int colour = 23;
    // Timing as TiMidity++'s wrd_read.c keeps it: the position in RCP ticks, @WMODE(n, m)'s n (what a line
    // advances: (n + 1) / 24 quarter notes, a bar when n <= 0) and m, and @OFFSET's bars.
    double tick = 0.0;
    int wmodeSteps = 0;
    int wmode = 0;
    int offsetBars = 0;
    bool textOn = true;

    TextScreen()
    {
        reset();
    }

    void reset()
    {
        for (auto& cell : cells)
        {
            cell.bytes = " ";
            cell.colour = 23;
        }
        x = 1;
        y = 1;
        colour = 23;
        tick = 0.0;
        wmodeSteps = 0;
        wmode = 0;
        offsetBars = 0;
        textOn = true;
    }

    static bool isShiftJisLead (const std::uint8_t value) noexcept
    {
        return (value >= 0x81 && value <= 0x9f)
            || (value >= 0xe0 && value <= 0xfc);
    }

    static bool isAsciiSpace (const std::uint8_t value) noexcept
    {
        return value == static_cast<std::uint8_t> (' ')
            || value == static_cast<std::uint8_t> ('\t');
    }

    std::size_t index() const noexcept
    {
        return static_cast<std::size_t> (y - 1) * WrdDisplayFrame::columns
             + static_cast<std::size_t> (x - 1);
    }

    void clearCell (int column, int row, std::uint8_t fillColour = 23)
    {
        if (column < 1 || column > static_cast<int> (WrdDisplayFrame::columns)
            || row < 1 || row > static_cast<int> (WrdDisplayFrame::rows))
            return;

        auto& cell = cells[static_cast<std::size_t> (row - 1) * WrdDisplayFrame::columns
                           + static_cast<std::size_t> (column - 1)];
        cell.bytes = " ";
        cell.colour = fillColour;
    }

    void clearAll()
    {
        for (auto& cell : cells)
        {
            cell.bytes = " ";
            cell.colour = 23;
        }
    }

    void clearRange (int firstColumn, int firstRow,
                     int lastColumn, int lastRow,
                     std::uint8_t fillColour = 23)
    {
        firstColumn = std::clamp (firstColumn, 1, static_cast<int> (WrdDisplayFrame::columns));
        lastColumn = std::clamp (lastColumn, 1, static_cast<int> (WrdDisplayFrame::columns));
        firstRow = std::clamp (firstRow, 1, static_cast<int> (WrdDisplayFrame::rows));
        lastRow = std::clamp (lastRow, 1, static_cast<int> (WrdDisplayFrame::rows));
        if (firstColumn > lastColumn || firstRow > lastRow)
            return;

        for (int row = firstRow; row <= lastRow; ++row)
            for (int column = firstColumn; column <= lastColumn; ++column)
                clearCell (column, row, fillColour);
    }

    void locate (int column, int row)
    {
        x = std::clamp (column, 1, static_cast<int> (WrdDisplayFrame::columns));
        y = std::clamp (row, 1, static_cast<int> (WrdDisplayFrame::rows));
    }

    void scrollUp()
    {
        for (int row = 1; row < static_cast<int> (WrdDisplayFrame::rows); ++row)
        {
            for (int column = 1; column <= static_cast<int> (WrdDisplayFrame::columns); ++column)
            {
                const auto source = static_cast<std::size_t> (row) * WrdDisplayFrame::columns
                                  + static_cast<std::size_t> (column - 1);
                auto& destination = cells[static_cast<std::size_t> (row - 1)
                                           * WrdDisplayFrame::columns
                                           + static_cast<std::size_t> (column - 1)];
                destination = cells[source];
            }
        }

        clearRange (1, static_cast<int> (WrdDisplayFrame::rows),
                    static_cast<int> (WrdDisplayFrame::columns),
                    static_cast<int> (WrdDisplayFrame::rows));
    }

    void nextLine()
    {
        x = 1;
        if (y < static_cast<int> (WrdDisplayFrame::rows))
            ++y;
        else
            scrollUp();
    }

    void moveRight()
    {
        if (x < static_cast<int> (WrdDisplayFrame::columns))
            ++x;
        else
            nextLine();
    }

    void putBytes (const std::string& bytes)
    {
        if (! textOn || bytes.empty())
            return;

        if (x > static_cast<int> (WrdDisplayFrame::columns))
            nextLine();

        const auto cellIndex = index();
        auto& cell = cells[cellIndex];
        cell.bytes = bytes;
        cell.colour = static_cast<std::uint8_t> (std::clamp (colour, 0, 47));

        // A Japanese double-byte character occupies two MIMPI columns.  The
        // second cell stays blank but is coloured so the window keeps the
        // original character-cell spacing.
        if (bytes.size() == 2 && x < static_cast<int> (WrdDisplayFrame::columns))
        {
            auto& secondCell = cells[cellIndex + 1];
            secondCell.bytes = " ";
            secondCell.colour = cell.colour;
            x += 2;
        }
        else
        {
            moveRight();
        }
    }

    void putByte (const std::uint8_t value)
    {
        if (value == '\n')
        {
            nextLine();
            return;
        }

        if (value == '\r')
        {
            x = 1;
            return;
        }

        if (value == '\b')
        {
            x = std::max (1, x - 1);
            return;
        }

        if (value == '\t')
        {
            const auto nextTab = ((x - 1) / 8 + 1) * 8 + 1;
            locate (std::min (nextTab, static_cast<int> (WrdDisplayFrame::columns)), y);
            return;
        }

        if (value < 0x20)
            return;

        putBytes (std::string (1, static_cast<char> (value)));
    }

    void applyEscape (const std::string& sequence)
    {
        if (sequence.empty())
            return;

        // @ESC(str) supplies the part after ESC[, while raw WRD text may
        // contain the complete ESC[... sequence.
        std::string body = sequence;
        if (body[0] == '\x1b')
        {
            body.erase (body.begin());
            if (! body.empty() && body.front() == '[')
                body.erase (body.begin());
        }
        else if (! body.empty() && body.front() == '[')
        {
            body.erase (body.begin());
        }

        if (body.empty())
            return;

        const auto final = body.back();
        body.pop_back();
        if (final == 'J')
        {
            const auto value = body.empty() ? 0 : std::atoi (body.c_str());
            if (value == 2)
                clearAll();
            else if (value == 0)
                clearRange (x, y, static_cast<int> (WrdDisplayFrame::columns),
                            static_cast<int> (WrdDisplayFrame::rows));
            return;
        }

        if (final == 'K')
        {
            const auto value = body.empty() ? 0 : std::atoi (body.c_str());
            if (value == 2)
                clearRange (1, y, static_cast<int> (WrdDisplayFrame::columns), y);
            else if (value == 1)
                clearRange (1, y, x, y);
            else
                clearRange (x, y, static_cast<int> (WrdDisplayFrame::columns), y);
            return;
        }

        if (final == 'H' || final == 'f')
        {
            int row = 1;
            int column = 1;
            const auto separator = body.find (';');
            if (separator == std::string::npos)
            {
                if (! body.empty())
                    row = std::max (1, std::atoi (body.c_str()));
            }
            else
            {
                row = std::max (1, std::atoi (body.substr (0, separator).c_str()));
                column = std::max (1, std::atoi (body.substr (separator + 1).c_str()));
            }
            locate (column, row);
            return;
        }

        const auto distance = std::max (1, body.empty() ? 1 : std::atoi (body.c_str()));
        switch (final)
        {
            case 'A': locate (x, y - distance); break;
            case 'B': locate (x, y + distance); break;
            case 'C': locate (x + distance, y); break;
            case 'D': locate (x - distance, y); break;
            case 'E': locate (1, y + distance); break;
            case 'F': locate (1, y - distance); break;
            default: break;
        }
    }

    void writeLyrics (const std::string& text, bool endsLine)
    {
        for (std::size_t indexInText = 0; indexInText < text.size(); ++indexInText)
        {
            const auto value = static_cast<std::uint8_t> (text[indexInText]);

            if (value == 0x1b)
            {
                auto end = indexInText + 1;
                while (end < text.size()
                       && ! std::isalpha (static_cast<unsigned char> (text[end])))
                    ++end;
                if (end < text.size())
                {
                    applyEscape (text.substr (indexInText, end - indexInText + 1));
                    indexInText = end;
                }
                continue;
            }

            if (wmode == 1)
            {
                if (value == '_' || value == '|')
                    continue;

                if (value == '\\')
                {
                    if (indexInText + 1 < text.size())
                        putByte (static_cast<std::uint8_t> (text[++indexInText]));
                    continue;
                }
            }

            if (isShiftJisLead (value) && indexInText + 1 < text.size())
            {
                putBytes (text.substr (indexInText, 2));
                ++indexInText;
            }
            else
            {
                putByte (value);
            }
        }

        // A physical WRD line ends the current text line, unless it ends in
        // ';' (or a command follows on it): titles written one character per
        // timing step ("X;" / "@" / "Y;") stay on one row.  Blank lines are
        // timing-bearing lyric records and still move down.
        if (endsLine)
            nextLine();
    }

    void scroll (const std::vector<int>& values)
    {
        const auto firstColumn = values.size() > 0 ? values[0] : 1;
        const auto firstRow = values.size() > 1 ? values[1] : 1;
        const auto lastColumn = values.size() > 2 ? values[2]
                                                  : static_cast<int> (WrdDisplayFrame::columns);
        const auto lastRow = values.size() > 3 ? values[3]
                                               : static_cast<int> (WrdDisplayFrame::rows);
        const auto mode = values.size() > 4 ? values[4] : 0;

        if (mode == 0 && firstColumn == 1 && lastColumn == static_cast<int> (WrdDisplayFrame::columns))
        {
            if (firstRow == 1 && lastRow == static_cast<int> (WrdDisplayFrame::rows))
            {
                scrollUp();
                return;
            }

            const auto top = std::clamp (firstRow, 1, static_cast<int> (WrdDisplayFrame::rows));
            const auto bottom = std::clamp (lastRow, top, static_cast<int> (WrdDisplayFrame::rows));
            for (int row = top; row < bottom; ++row)
            {
                for (int column = 1; column <= static_cast<int> (WrdDisplayFrame::columns); ++column)
                {
                    auto& destination = cells[static_cast<std::size_t> (row - 1)
                                               * WrdDisplayFrame::columns
                                               + static_cast<std::size_t> (column - 1)];
                    const auto source = static_cast<std::size_t> (row) * WrdDisplayFrame::columns
                                      + static_cast<std::size_t> (column - 1);
                    destination = cells[source];
                }
            }
            clearRange (1, bottom, static_cast<int> (WrdDisplayFrame::columns), bottom);
        }
    }
};

/**
    The PC-98 graphics screen as TiMidity++'s WRD tracer models it (x_wrdwindow.c): two 640x400 pages of
    16-colour indices, the one drawn on (@GSCREEN's first argument) and the one shown (its second), and 20
    palette banks of which bank 0 is the one on screen.
*/
struct GraphicsScreen
{
    static constexpr int width = WrdBackgroundImage::width;
    static constexpr int height = WrdBackgroundImage::height;
    static constexpr GraphicsPalette defaultPalette {
        0x000, 0x00f, 0xf00, 0xf0f, 0x0f0, 0x0ff, 0xff0, 0xfff,
        0x777, 0x00a, 0xa00, 0xa0a, 0x0a0, 0x0aa, 0xaa0, 0xaaa
    };

    std::array<std::vector<std::uint8_t>, 2> pages;
    std::array<int, 2> snapshots { -1, -1 };   // wrdBackgrounds index of each page as it is; -1 = changed since
    std::array<GraphicsPalette, 20> banks {};
    int active = 0;
    int shown = 0;
    bool on = true;

    GraphicsScreen() { startup(); }

    void startup()
    {
        for (auto& page : pages)
            page.assign (static_cast<std::size_t> (width * height), 0);
        snapshots = { -1, -1 };
        banks.fill (defaultPalette);
        active = shown = 0;
        on = true;
    }

    void clear() { std::fill (pages[static_cast<std::size_t> (active)].begin(), pages[static_cast<std::size_t> (active)].end(), 0); snapshots[static_cast<std::size_t> (active)] = -1; }

    void plot (int x, int y, int colour)
    {
        if (x < 0 || y < 0 || x >= width || y >= height)
            return;
        pages[static_cast<std::size_t> (active)][static_cast<std::size_t> (y * width + x)] = static_cast<std::uint8_t> (colour & 15);
        snapshots[static_cast<std::size_t> (active)] = -1;
    }

    void line (int x1, int y1, int x2, int y2, int colour)
    {
        const int dx = std::abs (x2 - x1), dy = -std::abs (y2 - y1);
        const int sx = x1 < x2 ? 1 : -1, sy = y1 < y2 ? 1 : -1;
        for (int error = dx + dy;;)
        {
            plot (x1, y1, colour);
            if (x1 == x2 && y1 == y2)
                return;
            const int twice = 2 * error;
            if (twice >= dy) { error += dy; x1 += sx; }
            if (twice <= dx) { error += dx; y1 += sy; }
        }
    }

    void fill (int x1, int y1, int x2, int y2, int colour)
    {
        for (int y = std::max (0, std::min (y1, y2)); y <= std::min (height - 1, std::max (y1, y2)); ++y)
            for (int x = std::max (0, std::min (x1, x2)); x <= std::min (width - 1, std::max (x1, x2)); ++x)
                plot (x, y, colour);
    }

    // @GLINE: sw 0 a line in p1, 1 a box outline in p1, 2 a box filled with p2.
    void gline (int x1, int y1, int x2, int y2, int p1, int sw, int p2)
    {
        if (sw == 2)
            return fill (x1, y1, x2, y2, p2);
        if (sw != 1)
            return line (x1, y1, x2, y2, p1);
        line (x1, y1, x2, y1, p1); line (x2, y1, x2, y2, p1);
        line (x2, y2, x1, y2, p1); line (x1, y2, x1, y1, p1);
    }

    // @GCIRCLE: sw 2 a disc in p2, otherwise a circle in p1.
    void circle (int cx, int cy, int r, int p1, int sw, int p2)
    {
        for (int y = -r; y <= r; ++y)
            for (int x = -r; x <= r; ++x)
            {
                const int d = x * x + y * y;
                if (sw == 2 ? d <= r * r : (d <= r * r && d > (r - 1) * (r - 1)))
                    plot (cx + x, cy + y, sw == 2 ? p2 : p1);
            }
    }

    // @GMOVE: the rectangle (x1,y1)-(x2,y2) of page `from` to (xd,yd) on page `to`, in whole 8-pixel
    // columns as the tracer aligns them; sw 1 exchanges the two rectangles.
    void move (int x1, int y1, int x2, int y2, int xd, int yd, int from, int to, int sw)
    {
        if (from < 0 || from > 1 || to < 0 || to > 1)
            return;
        x1 &= ~7; xd &= ~7; x2 |= 7;
        auto& source = pages[static_cast<std::size_t> (from)];
        auto& target = pages[static_cast<std::size_t> (to)];
        const auto sourceBefore = source, targetBefore = target;   // the rectangles may overlap on one page
        for (int y = 0; y <= y2 - y1; ++y)
            for (int x = 0; x <= x2 - x1; ++x)
            {
                const int sx = x1 + x, sy = y1 + y, tx = xd + x, ty = yd + y;
                if (sx < 0 || sy < 0 || sx >= width || sy >= height || tx < 0 || ty < 0 || tx >= width || ty >= height)
                    continue;
                const auto s = static_cast<std::size_t> (sy * width + sx), t = static_cast<std::size_t> (ty * width + tx);
                target[t] = sourceBefore[s];
                if (sw == 1)
                    source[s] = targetBefore[t];
            }
        snapshots[static_cast<std::size_t> (from)] = snapshots[static_cast<std::size_t> (to)] = -1;
    }

    // @MAG: drawn on the active page at (x, y), the header's origin when omitted, from the origin's 8-pixel column.
    void drawMag (const MagImage& image, int x, int y)
    {
        x -= image.originX % 8;
        for (int row = 0; row < image.height; ++row)
            for (int column = 0; column < image.width; ++column)
                plot (x + column, y + row, image.pixels[static_cast<std::size_t> (row * image.width + column)]);
    }
};

bool isLineBreak (const std::uint8_t value) noexcept
{
    return value == '\r' || value == '\n' || value == 0x85;
}

bool isAsciiLetter (const std::uint8_t value) noexcept
{
    return (value >= static_cast<std::uint8_t> ('a') && value <= static_cast<std::uint8_t> ('z'))
        || (value >= static_cast<std::uint8_t> ('A') && value <= static_cast<std::uint8_t> ('Z'));
}

std::string lowerAscii (const std::string& value)
{
    auto result = value;
    for (auto& character : result)
        character = static_cast<char> (std::tolower (static_cast<unsigned char> (character)));
    return result;
}

std::size_t skipAsciiSpace (const std::string& data, std::size_t position, std::size_t end)
{
    while (position < end
           && (data[position] == ' ' || data[position] == '\t'))
        ++position;
    return position;
}

bool readFileContents (const std::string& path,
                       std::string& contents,
                       const std::size_t maximumSize = maximumWrdFileSize)
{
    contents.clear();
    auto* file = std::fopen (path.c_str(), "rb");
    if (file == nullptr)
        return false;

    std::fseek (file, 0, SEEK_END);
    const auto size = std::ftell (file);
    std::rewind (file);
    if (size < 0 || static_cast<std::size_t> (size) > maximumSize)
    {
        std::fclose (file);
        return false;
    }

    contents.resize (static_cast<std::size_t> (size));
    const auto loaded = contents.empty()
        || std::fread (contents.data(), 1, contents.size(), file) == contents.size();
    std::fclose (file);
    if (! loaded)
    {
        contents.clear();
        return false;
    }
    return true;
}

bool fileExists (const std::string& path)
{
    auto* file = std::fopen (path.c_str(), "rb");
    if (file == nullptr)
        return false;
    std::fclose (file);
    return true;
}

bool readLittleEndian16 (const std::string& data,
                         const std::size_t offset,
                         std::uint16_t& value)
{
    if (offset > data.size() || sizeof (std::uint16_t) > data.size() - offset)
        return false;

    const auto byteAt = [&data] (const std::size_t index)
    {
        return static_cast<std::uint32_t> (static_cast<unsigned char> (data[index]));
    };
    value = static_cast<std::uint16_t> (byteAt (offset)
                                      | (byteAt (offset + 1) << 8));
    return true;
}

bool readLittleEndian32 (const std::string& data,
                         const std::size_t offset,
                         std::uint32_t& value)
{
    if (offset > data.size() || sizeof (std::uint32_t) > data.size() - offset)
        return false;

    const auto byteAt = [&data] (const std::size_t index)
    {
        return static_cast<std::uint32_t> (static_cast<unsigned char> (data[index]));
    };
    value = byteAt (offset)
          | (byteAt (offset + 1) << 8)
          | (byteAt (offset + 2) << 16)
          | (byteAt (offset + 3) << 24);
    return true;
}

bool checkedMagRange (const std::string& data,
                      const std::size_t base,
                      const std::uint32_t relativeOffset,
                      const std::uint32_t size,
                      std::size_t& absoluteOffset)
{
    if (base > data.size()
        || static_cast<std::size_t> (relativeOffset) > data.size() - base)
        return false;

    absoluteOffset = base + static_cast<std::size_t> (relativeOffset);
    return static_cast<std::size_t> (size) <= data.size() - absoluteOffset;
}

/**
    Decode the packed MAKI02/MAG format into palette indices.

    MAG has a persistent per-x-unit copy flag.  Flag A tells us which entries
    in flag B change on each row; a non-zero flag B nibble copies a previously
    decoded four-pixel (16 colour) or two-pixel (256 colour) unit.  This is
    intentionally kept here, on the file-loading side, rather than in the
    audio callback or the component's paint method.
*/
bool decodeMagImage (const std::string& data,
                     MagImage& destination,
                     std::string& error)
{
    destination = {};
    error.clear();

    const auto fail = [&error] (const char* message)
    {
        error = message;
        return false;
    };

    if (data.size() < 8 || data.compare (0, 8, "MAKI02  ") != 0)
        return fail ("MAG magic is not MAKI02");

    // The fixed MAKI02 preamble is 31 bytes; the memo ends at the first
    // Ctrl-Z and the 32-byte image header follows it.
    const auto memoEnd = data.find (static_cast<char> (0x1a), 31);
    if (memoEnd == std::string::npos)
        return fail ("MAG memo terminator is missing");

    const auto headerOffset = memoEnd + 1;
    if (headerOffset > data.size() || 32 > data.size() - headerOffset)
        return fail ("MAG header is truncated");
    if (static_cast<unsigned char> (data[headerOffset]) != 0)
        return fail ("MAG header marker is invalid");

    const auto screenMode = static_cast<std::uint8_t> (
        static_cast<unsigned char> (data[headerOffset + 3]));
    const auto palette256 = (screenMode & 0x80u) != 0;
    const auto pixelUnit = palette256 ? 4u : 8u;
    const auto colourCount = palette256 ? 256u : 16u;

    std::uint16_t startX = 0;
    std::uint16_t startY = 0;
    std::uint16_t endX = 0;
    std::uint16_t endY = 0;
    if (! readLittleEndian16 (data, headerOffset + 4, startX)
        || ! readLittleEndian16 (data, headerOffset + 6, startY)
        || ! readLittleEndian16 (data, headerOffset + 8, endX)
        || ! readLittleEndian16 (data, headerOffset + 10, endY))
        return fail ("MAG dimensions are truncated");

    const auto firstXUnit = static_cast<std::uint32_t> (startX) / pixelUnit;
    const auto lastXUnit = static_cast<std::uint32_t> (endX) / pixelUnit;
    if (lastXUnit < firstXUnit || endY < startY)
        return fail ("MAG dimensions are invalid");

    const auto width64 = static_cast<std::uint64_t> (lastXUnit - firstXUnit + 1u)
                       * pixelUnit;
    const auto height64 = static_cast<std::uint64_t> (endY - startY) + 1u;
    const auto outputHeight64 = (screenMode & 1u) != 0
        ? height64 * 2u
        : height64;
    const auto rgbBytes64 = width64 * outputHeight64;

    if (width64 == 0 || outputHeight64 == 0
        || rgbBytes64 > maximumDecodedMagBytes
        || width64 > static_cast<std::uint64_t> (std::numeric_limits<int>::max())
        || outputHeight64 > static_cast<std::uint64_t> (std::numeric_limits<int>::max()))
        return fail ("MAG image is too large");

    std::uint32_t flagAOffset = 0;
    std::uint32_t flagBOffset = 0;
    std::uint32_t flagBSize = 0;
    std::uint32_t pixelOffset = 0;
    std::uint32_t pixelSize = 0;
    if (! readLittleEndian32 (data, headerOffset + 12, flagAOffset)
        || ! readLittleEndian32 (data, headerOffset + 16, flagBOffset)
        || ! readLittleEndian32 (data, headerOffset + 20, flagBSize)
        || ! readLittleEndian32 (data, headerOffset + 24, pixelOffset)
        || ! readLittleEndian32 (data, headerOffset + 28, pixelSize)
        || flagBOffset < flagAOffset)
        return fail ("MAG data offsets are invalid");

    const auto flagASize = flagBOffset - flagAOffset;
    std::size_t paletteOffset = 0;
    if (headerOffset > data.size()
        || 32 > data.size() - headerOffset
        || static_cast<std::size_t> (colourCount * 3u)
               > data.size() - (headerOffset + 32))
        return fail ("MAG palette is truncated");
    paletteOffset = headerOffset + 32;

    std::size_t flagAStart = 0;
    std::size_t flagBStart = 0;
    std::size_t pixelsStart = 0;
    if (! checkedMagRange (data, headerOffset, flagAOffset, flagASize, flagAStart)
        || ! checkedMagRange (data, headerOffset, flagBOffset, flagBSize, flagBStart)
        || ! checkedMagRange (data, headerOffset, pixelOffset, pixelSize, pixelsStart))
        return fail ("MAG compressed data is outside the file");

    const auto width = static_cast<std::size_t> (width64);
    const auto height = static_cast<std::size_t> (height64);
    const auto numXUnits = width / pixelUnit;
    const auto expectedFlagBits = static_cast<std::uint64_t> (numXUnits) * height;
    if (static_cast<std::uint64_t> (flagASize) * 8u < expectedFlagBits)
        return fail ("MAG flag A data is truncated");

    const auto rgbBytes = static_cast<std::size_t> (rgbBytes64);
    std::vector<std::uint8_t> decoded (width * height, 0);
    std::vector<std::uint8_t> lineFlags (numXUnits, 0);
    std::size_t flagABit = 0;
    std::size_t flagBPosition = 0;
    std::size_t pixelPosition = 0;

    constexpr std::array<int, 16> copyX {
        0, 1, 2, 4, 0, 1, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0
    };
    constexpr std::array<int, 16> copyY {
        0, 0, 0, 0, 1, 1, 2, 2, 2, 4, 4, 4, 8, 8, 8, 16
    };
    const auto copyPixels = palette256 ? 2u : 4u;

    const auto putPalettePixel = [&] (const std::size_t x,
                                      const std::size_t y,
                                      const std::uint8_t colour)
    {
        if (x >= width || y >= height || colour >= colourCount)
            return false;

        // ponytail: 256-colour MAGs keep the low 4 bits; the WRD screen has 16 colours.
        decoded[y * width + x] = static_cast<std::uint8_t> (colour & 0x0fu);
        return true;
    };

    const auto readPixelByte = [&] (std::uint8_t& value)
    {
        if (pixelPosition >= pixelSize)
            return false;
        value = static_cast<std::uint8_t> (
            static_cast<unsigned char> (data[pixelsStart + pixelPosition++]));
        return true;
    };

    for (std::size_t row = 0; row < height; ++row)
    {
        for (auto& lineFlag : lineFlags)
        {
            if (flagABit >= expectedFlagBits)
                return fail ("MAG flag A bit stream ended early");

            const auto flagByte = static_cast<std::uint8_t> (
                static_cast<unsigned char> (data[flagAStart + flagABit / 8u]));
            const auto flagChanged = (flagByte & (0x80u >> (flagABit & 7u))) != 0;
            ++flagABit;
            if (flagChanged)
            {
                if (flagBPosition >= flagBSize)
                    return fail ("MAG flag B data is truncated");
                lineFlag ^= static_cast<std::uint8_t> (
                    static_cast<unsigned char> (data[flagBStart + flagBPosition++]));
            }
        }

        std::size_t destinationX = 0;
        const auto decodeNibble = [&] (const std::uint8_t flag)
        {
            if (flag == 0)
            {
                if (palette256)
                {
                    for (unsigned int index = 0; index < 2; ++index)
                    {
                        std::uint8_t colour = 0;
                        if (! readPixelByte (colour)
                            || ! putPalettePixel (destinationX++, row, colour))
                            return false;
                    }
                }
                else
                {
                    for (unsigned int index = 0; index < 2; ++index)
                    {
                        std::uint8_t packed = 0;
                        if (! readPixelByte (packed)
                            || ! putPalettePixel (destinationX++, row,
                                                  static_cast<std::uint8_t> (packed >> 4))
                            || ! putPalettePixel (destinationX++, row,
                                                  static_cast<std::uint8_t> (packed & 0x0f)))
                            return false;
                    }
                }
                return true;
            }

            const auto sourceXDelta = static_cast<std::size_t> (copyX[flag]) * copyPixels;
            const auto sourceYDelta = static_cast<std::size_t> (copyY[flag]);
            if (sourceXDelta > destinationX || sourceYDelta > row
                || destinationX + copyPixels > width)
                return false;

            const auto sourceX = destinationX - sourceXDelta;
            const auto sourceY = row - sourceYDelta;
            if (sourceX + copyPixels > width)
                return false;

            for (unsigned int pixel = 0; pixel < copyPixels; ++pixel)
                decoded[row * width + destinationX + pixel] = decoded[sourceY * width + sourceX + pixel];
            destinationX += copyPixels;
            return true;
        };

        for (const auto lineFlag : lineFlags)
        {
            if (! decodeNibble (static_cast<std::uint8_t> (lineFlag >> 4))
                || ! decodeNibble (static_cast<std::uint8_t> (lineFlag & 0x0f)))
                return fail ("MAG pixel copy data is invalid");
        }

        if (destinationX != width)
            return fail ("MAG row width is invalid");
    }

    std::vector<std::uint8_t> output (rgbBytes, 0);
    const auto outputHeight = static_cast<std::size_t> (outputHeight64);
    const auto rowBytes = width;
    for (std::size_t row = 0; row < height; ++row)
    {
        const auto source = decoded.data() + row * rowBytes;
        const auto firstOutputRow = (screenMode & 1u) != 0 ? row * 2u : row;
        const auto repeatRows = (screenMode & 1u) != 0 ? 2u : 1u;
        for (std::size_t repeat = 0; repeat < repeatRows; ++repeat)
        {
            const auto target = output.data() + (firstOutputRow + repeat) * rowBytes;
            std::copy_n (source, rowBytes, target);
        }
    }

    // Palette entries are stored in GRB order, 8 bits each; the screen has 4 bits a channel.
    for (std::size_t colour = 0; colour < destination.palette.size(); ++colour)
    {
        const auto source = paletteOffset + colour * 3u;
        const auto channel = [&] (std::size_t offset)
        { return static_cast<std::uint16_t> (static_cast<unsigned char> (data[source + offset]) >> 4); };
        destination.palette[colour] = static_cast<std::uint16_t> ((channel (1) << 8) | (channel (0) << 4) | channel (2));
    }

    destination.originX = startX;
    destination.originY = startY;
    destination.width = static_cast<int> (width);
    destination.height = static_cast<int> (outputHeight);
    destination.pixels = std::move (output);
    return true;
}

std::string companionPath (const std::string& rcpPath, const char* extension)
{
    const auto slash = rcpPath.find_last_of ("/\\");
    const auto dot = rcpPath.find_last_of ('.');
    const auto stem = dot != std::string::npos && (slash == std::string::npos || dot > slash)
                    ? rcpPath.substr (0, dot)
                    : rcpPath;
    return stem + "." + extension;
}

std::string findCompanion (const std::string& rcpPath)
{
    const auto lower = companionPath (rcpPath, "wrd");
    if (fileExists (lower))
        return lower;

    const auto upper = companionPath (rcpPath, "WRD");
    if (fileExists (upper))
        return upper;

    return {};
}

std::string findMagCompanion (const std::string& rcpPath)
{
    for (const auto* extension : { "MAG", "Mag", "mag" })
    {
        const auto candidate = companionPath (rcpPath, extension);
        if (fileExists (candidate))
            return candidate;
    }

    return {};
}

std::string trimAscii (std::string value)
{
    const auto isSpace = [] (const char character)
    {
        return character == ' ' || character == '\t';
    };

    while (! value.empty() && isSpace (value.front()))
        value.erase (value.begin());
    while (! value.empty() && isSpace (value.back()))
        value.pop_back();

    if (value.size() >= 2
        && ((value.front() == '"' && value.back() == '"')
            || (value.front() == '\'' && value.back() == '\'')))
    {
        value = value.substr (1, value.size() - 2);
    }
    return value;
}

std::string findMagPath (const std::string& wrdPath,
                         const std::string& requestedName)
{
    const auto requested = trimAscii (requestedName);
    if (requested.empty())
        return {};

    const auto isAbsolute = requested.front() == '/' || requested.front() == '\\'
                         || (requested.size() > 1 && requested[1] == ':');
    const auto wrdDirectoryEnd = wrdPath.find_last_of ("/\\");
    const auto directory = wrdDirectoryEnd == std::string::npos
        ? std::string {}
        : wrdPath.substr (0, wrdDirectoryEnd + 1);
    const auto basePath = isAbsolute ? requested : directory + requested;
    const auto extensionDot = basePath.find_last_of ('.');
    const auto lastSlash = basePath.find_last_of ("/\\");
    const auto hasExtension = extensionDot != std::string::npos
                           && (lastSlash == std::string::npos || extensionDot > lastSlash);
    const auto stem = hasExtension ? basePath.substr (0, extensionDot) : basePath;

    const auto candidates = std::array<std::string, 4> {
        basePath,
        stem + ".MAG",
        stem + ".Mag",
        stem + ".mag"
    };
    for (const auto& candidate : candidates)
    {
        if (fileExists (candidate))
            return candidate;
    }
    return {};
}

void appendWarning (std::string& warning, const std::string& message)
{
    if (message.empty())
        return;
    if (! warning.empty())
        warning += "; ";
    warning += message;
}

struct WrdAssetStore
{
    const std::string& wrdPath;
    std::string& warning;
    std::vector<std::pair<std::string, MagImage>> mags;   // decoded once per file

    const MagImage* loadNamed (const std::string& name)
    {
        const auto path = findMagPath (wrdPath, name);
        if (path.empty())
        {
            appendWarning (warning, "MAG companion could not be found: " + trimAscii (name));
            return nullptr;
        }
        return loadPath (path);
    }

    const MagImage* loadPath (const std::string& path)
    {
        for (const auto& [loadedPath, image] : mags)
            if (loadedPath == path)
                return &image;

        std::string contents;
        if (! readFileContents (path, contents, maximumMagFileSize))
        {
            appendWarning (warning, "MAG companion could not be read: " + path);
            return nullptr;
        }

        MagImage image;
        std::string error;
        if (! decodeMagImage (contents, image, error))
        {
            appendWarning (warning, "MAG companion is invalid (" + path + "): " + error);
            return nullptr;
        }

        mags.emplace_back (path, std::move (image));
        return &mags.back().second;
    }
};

std::size_t findLineEnd (const std::string& data, std::size_t start)
{
    std::size_t position = start;
    while (position < data.size())
    {
        const auto value = static_cast<std::uint8_t> (data[position]);
        if (isLineBreak (value))
            break;
        if (TextScreen::isShiftJisLead (value) && position + 1 < data.size())
        {
            position += 2;
            continue;
        }
        ++position;
    }
    return position;
}

std::size_t skipLineBreaks (const std::string& data, std::size_t position)
{
    if (position >= data.size())
        return position;

    if (data[position] == '\r' && position + 1 < data.size() && data[position + 1] == '\n')
        return position + 2;
    return position + 1;
}

bool parseWrdTokens (const std::string& data,
                     std::vector<WrdToken>& tokens,
                     std::string& warning)
{
    tokens.clear();
    warning.clear();

    std::size_t lineStart = 0;
    while (lineStart < data.size())
    {
        const auto lineEnd = findLineEnd (data, lineStart);
        std::size_t cursor = lineStart;
        bool emittedToken = false;
        const auto lineFirstToken = tokens.size();

        while (cursor < lineEnd)
        {
            const auto candidate = skipAsciiSpace (data, cursor, lineEnd);
            if (candidate < lineEnd
                && (data[candidate] == '@' || data[candidate] == '^'))
            {
                cursor = candidate;
                const auto marker = data[cursor++];
                const auto nameStart = cursor;
                while (cursor < lineEnd
                       && isAsciiLetter (static_cast<std::uint8_t> (data[cursor])))
                    ++cursor;

                WrdToken token;
                token.command = true;
                token.name = lowerAscii (std::string (1, marker)
                                         + data.substr (nameStart, cursor - nameStart));
                cursor = skipAsciiSpace (data, cursor, lineEnd);

                if (token.name == "@rem" || token.name == "@remark")
                {
                    // Comments are still timing records in the original
                    // parser, but their remainder is never another token.
                    token.continuing = false;
                    tokens.push_back (std::move (token));
                    emittedToken = true;
                    cursor = lineEnd;
                    continue;
                }

                if (cursor < lineEnd && data[cursor] == '(')
                {
                    const auto argumentStart = ++cursor;
                    int depth = 1;
                    while (cursor < lineEnd && depth > 0)
                    {
                        if (data[cursor] == '(')
                            ++depth;
                        else if (data[cursor] == ')')
                            --depth;
                        ++cursor;
                    }

                    if (depth != 0)
                    {
                        warning = "WRD command has an unterminated argument list";
                        token.arguments = data.substr (argumentStart, lineEnd - argumentStart);
                    }
                    else
                    {
                        token.arguments = data.substr (argumentStart,
                                                        cursor - argumentStart - 1);
                    }
                }

                auto afterCommand = skipAsciiSpace (data, cursor, lineEnd);
                const bool hasSemicolon = afterCommand < lineEnd && data[afterCommand] == ';';
                if (hasSemicolon)
                    ++afterCommand;
                const auto nextToken = skipAsciiSpace (data, afterCommand, lineEnd);
                token.continuing = hasSemicolon || nextToken < lineEnd;
                tokens.push_back (std::move (token));
                emittedToken = true;
                cursor = afterCommand;
                continue;
            }

            const auto textStart = cursor;
            auto textEnd = textStart;
            while (textEnd < lineEnd)
            {
                const auto value = static_cast<std::uint8_t> (data[textEnd]);
                if (value == '@' || value == '^')
                    break;
                if (TextScreen::isShiftJisLead (value) && textEnd + 1 < lineEnd)
                    textEnd += 2;
                else
                    ++textEnd;
            }

            if (textEnd == textStart)
            {
                ++cursor;
                continue;
            }

            WrdToken token;
            token.text = data.substr (textStart, textEnd - textStart);
            auto trimEnd = token.text.size();
            while (trimEnd > 0 && TextScreen::isAsciiSpace (static_cast<std::uint8_t> (token.text[trimEnd - 1])))
                --trimEnd;
            if (trimEnd > 0 && token.text[trimEnd - 1] == ';')
            {
                token.text.erase (trimEnd - 1, 1);
                token.continuing = true;
            }
            else
            {
                token.continuing = false;
            }

            token.continuing = token.continuing || textEnd < lineEnd;
            tokens.push_back (std::move (token));
            emittedToken = true;
            cursor = textEnd;
        }

        // WrdFile treats an empty physical line as a lyric record.  Keeping
        // it matters for older WRD files such as GENKI^3.WRD.
        if (! emittedToken && lineStart == lineEnd)
            tokens.push_back ({ false, {}, {}, {}, false });

        // MIMPI treats a line with @WAIT as if it ended in ';' (TiMidity++'s mimpi_bug_emu): it does not advance.
        for (auto token = tokens.begin() + static_cast<std::ptrdiff_t> (lineFirstToken); token != tokens.end(); ++token)
            if (token->command && token->name == "@wait")
            {
                tokens.back().continuing = true;
                break;
            }

        if (lineEnd >= data.size())
            break;
        lineStart = skipLineBreaks (data, lineEnd);
    }

    return ! tokens.empty();
}

std::vector<int> parseIntegers (const std::string& arguments)
{
    std::vector<int> result;
    std::size_t position = 0;
    while (position < arguments.size())
    {
        const auto value = static_cast<unsigned char> (arguments[position]);
        if (std::isdigit (value) || (value == '-' && position + 1 < arguments.size()
                                      && std::isdigit (static_cast<unsigned char> (arguments[position + 1]))))
        {
            char* end = nullptr;
            const auto parsed = std::strtol (arguments.c_str() + position, &end, 10);
            if (end != nullptr && end != arguments.c_str() + position)
            {
                result.push_back (static_cast<int> (std::clamp<long> (
                    parsed, std::numeric_limits<int>::min(), std::numeric_limits<int>::max())));
                position = static_cast<std::size_t> (end - arguments.c_str());
                continue;
            }
        }
        ++position;
    }
    return result;
}

double ticksPerBar (const wrd::Timing& timing)
{
    return std::max (1.0, static_cast<double> (std::max (1, timing.timeBase)) * std::max (1, timing.beatNumerator)
                              * 4.0 / std::max (1, timing.beatDenominator));
}

double quarterTicks (const wrd::Timing& timing) { return static_cast<double> (std::max (1, timing.timeBase)); }

// The end of a line: (n + 1) / 24 quarter notes, or a bar while @WMODE's n is not 1-255.
void advanceWrdPosition (TextScreen& screen, const wrd::Timing& timing)
{
    screen.tick += screen.wmodeSteps <= 0 || screen.wmodeSteps >= 256
                       ? ticksPerBar (timing)
                       : (screen.wmodeSteps + 1) * quarterTicks (timing) / 24.0;
}

// @WAIT and @REST place `step` (1/48 quarter notes, at most a bar) within `bar` (0-based).
void placeInBar (TextScreen& screen, const wrd::Timing& timing, double bar, int step)
{
    screen.tick = std::max (0.0, bar) * ticksPerBar (timing)
                + std::min (std::max (0, step) * quarterTicks (timing) / 48.0, ticksPerBar (timing));
}

// The arguments of a command as written, comma separated and trimmed: "KY02.MAG,,,,1" has five.
std::vector<std::string> splitArguments (const std::string& arguments)
{
    std::vector<std::string> result;
    std::size_t start = 0;
    for (;;)
    {
        const auto comma = arguments.find (',', start);
        result.push_back (trimAscii (arguments.substr (start, comma == std::string::npos ? std::string::npos : comma - start)));
        if (comma == std::string::npos)
            return result;
        start = comma + 1;
    }
}

// One argument as a number; `fallback` when it is missing or empty.
int argumentAt (const std::vector<std::string>& arguments, std::size_t index, int fallback, int base = 10)
{
    if (index >= arguments.size() || arguments[index].empty())
        return fallback;
    auto text = arguments[index];
    if (! text.empty() && text.front() == '#')
        text.erase (text.begin());
    char* end = nullptr;
    const auto value = std::strtol (text.c_str(), &end, base);
    return end != text.c_str() ? static_cast<int> (value) : fallback;
}

/** Runs a WRD script into frames (text and graphics page) and the palette timeline. */
struct WrdPlayer
{
    const wrd::Timing& timing;
    SequenceFile& destination;
    WrdAssetStore& assets;
    const MagImage* defaultMag = nullptr;   // the song's own same-name MAG, shown at startup
    TextScreen screen;
    GraphicsScreen graphics;
    std::vector<WrdDisplayFrame> frames;
    bool changed = false;   // since the last frame

    WrdPlayer (const wrd::Timing& t, SequenceFile& d, WrdAssetStore& a) : timing (t), destination (d), assets (a) {}

    double tickNow() const { return screen.tick; }
    double secondsAt (double tick) const { return timing.secondsAtTick (static_cast<std::int64_t> (std::llround (tick))); }

    void showPalette (const GraphicsPalette& colours, double seconds)
    {
        destination.wrdPalettes.push_back ({ seconds, colours });
    }

    void setBank (int bank, const GraphicsPalette& colours)
    {
        if (bank < 0 || bank >= static_cast<int> (graphics.banks.size()))
            return;
        graphics.banks[static_cast<std::size_t> (bank)] = colours;
        if (bank == 0)
            showPalette (colours, secondsAt (tickNow()));
    }

    void drawMag (const MagImage& image, int x, int y, int p)
    {
        graphics.banks[17] = image.palette;
        graphics.banks[graphics.active == 0 ? 18 : 19] = image.palette;
        if ((p & 1) == 0)
            setBank (0, image.palette);
        if (p != 2)
            graphics.drawMag (image, x, y);
        changed = true;
    }

    // @STARTUP: text and graphics as at power-on, then the song's own MAG if it has one.
    void startup()
    {
        screen.clearAll();
        screen.locate (1, 1);
        screen.colour = 23;
        screen.textOn = true;
        graphics.startup();
        showPalette (graphics.banks[0], secondsAt (tickNow()));
        if (defaultMag != nullptr)
            drawMag (*defaultMag, defaultMag->originX, defaultMag->originY, 0);
        changed = true;
    }

    // A frame for the current position, if anything changed since the last one.
    void flush()
    {
        if (! changed)
            return;
        changed = false;

        WrdDisplayFrame frame;
        frame.seconds = secondsAt (tickNow());
        for (std::size_t cell = 0; cell < frame.colours.size(); ++cell)
            frame.colours[cell] = screen.cells[cell].colour;
        for (std::size_t row = 0; row < WrdDisplayFrame::rows; ++row)
        {
            auto& line = frame.lines[row];
            line.reserve (WrdDisplayFrame::columns);
            for (std::size_t column = 0; column < WrdDisplayFrame::columns; ++column)
            {
                const auto& cell = screen.cells[row * WrdDisplayFrame::columns + column];
                line += cell.bytes.empty() ? " " : cell.bytes;
            }
        }

        if (graphics.on)
        {
            // The shown page is copied only when it changed since its last copy.
            auto& snapshot = graphics.snapshots[static_cast<std::size_t> (graphics.shown)];
            if (snapshot < 0)
            {
                destination.wrdBackgrounds.push_back ({ graphics.pages[static_cast<std::size_t> (graphics.shown)] });
                snapshot = static_cast<int> (destination.wrdBackgrounds.size() - 1);
            }
            frame.backgroundIndex = snapshot;
        }
        frames.push_back (std::move (frame));
    }

    void apply (const WrdToken& token)
    {
        const auto values = parseIntegers (token.arguments);
        const auto arguments = splitArguments (token.arguments);
        const auto& name = token.name;

        // Commands that move the position: the frame for the position before them first.
        if (name == "@wait" || name == "@rest" || name == "@inkey" || name == "@offset" || name == "@wmode")
            flush();

        // @WAIT(bar, step): an absolute position (bars from 1, may go back); @REST(bars, step): bars on.
        const auto currentBar = std::floor (screen.tick / ticksPerBar (timing) + 1.0e-9);
        if (name == "@wait" || name == "@inkey")
            placeInBar (screen, timing, argumentAt (arguments, 0, static_cast<int> (currentBar) + 1) + screen.offsetBars - 1,
                        name == "@wait" ? argumentAt (arguments, 1, 0) : 0);
        else if (name == "@rest")
            placeInBar (screen, timing, currentBar + std::max (0, argumentAt (arguments, 0, 1)), argumentAt (arguments, 1, 0));
        else if (name == "@offset")
            screen.offsetBars = argumentAt (arguments, 0, 0);
        else if (name == "@wmode")
        {
            // Omitted arguments keep their values; the position is not touched.
            screen.wmodeSteps = argumentAt (arguments, 0, screen.wmodeSteps);
            screen.wmode = argumentAt (arguments, 1, screen.wmode);
        }
        else if (name == "@locate")
        {
            if (values.size() >= 2)
            {
                if (token.arguments.find (';') != std::string::npos)
                    screen.locate (values[1], values[0]);
                else
                    screen.locate (values[0], values[1]);
            }
        }
        else if (name == "@color")
        {
            screen.colour = values.empty() ? 23 : std::clamp (values[0], 0, 47);
        }
        else if (name == "@ton")
        {
            screen.textOn = values.empty() || values[0] != 0;
        }
        else if (name == "@startup")
        {
            startup();
        }
        else if (name == "@gon")
        {
            graphics.on = values.empty() || values[0] != 0;
            changed = true;
        }
        else if (name == "@gscreen")
        {
            graphics.active = std::clamp (argumentAt (arguments, 0, graphics.active), 0, 1);
            graphics.shown = std::clamp (argumentAt (arguments, 1, graphics.shown), 0, 1);
            changed = true;
        }
        else if (name == "@gcls")
        {
            graphics.clear();   // ponytail: every plane; @GMODE's plane mask is not modelled
            changed = true;
        }
        else if (name == "@gline" && values.size() >= 4)
        {
            graphics.gline (values[0], values[1], values[2], values[3], argumentAt (arguments, 4, 0),
                            argumentAt (arguments, 5, 0), argumentAt (arguments, 6, 0));
            changed = true;
        }
        else if (name == "@gcircle" && values.size() >= 3)
        {
            graphics.circle (values[0], values[1], values[2], argumentAt (arguments, 3, 0),
                             argumentAt (arguments, 4, 0), argumentAt (arguments, 5, 0));
            changed = true;
        }
        else if (name == "@gmove" && values.size() >= 6)
        {
            graphics.move (values[0], values[1], values[2], values[3], values[4], values[5],
                           argumentAt (arguments, 6, 0), argumentAt (arguments, 7, 0), argumentAt (arguments, 8, 0));
            changed = true;
        }
        else if (name == "@mag")
        {
            if (const auto* image = assets.loadNamed (arguments.empty() ? std::string() : arguments[0]))
                drawMag (*image, argumentAt (arguments, 1, image->originX), argumentAt (arguments, 2, image->originY),
                         argumentAt (arguments, 4, 0));
        }
        else if (name == "@pal" && (arguments.size() == 16 || arguments.size() == 17))
        {
            // 16 colours for the palette on screen, or a bank number and 16 colours; each 0xRGB.
            const auto first = arguments.size() - 16;
            GraphicsPalette colours {};
            for (std::size_t colour = 0; colour < colours.size(); ++colour)
                colours[colour] = static_cast<std::uint16_t> (argumentAt (arguments, first + colour, 0, 16) & 0xfff);
            setBank (first == 0 ? 0 : argumentAt (arguments, 0, 0), colours);
        }
        else if (name == "@fade" && values.size() >= 2)
        {
            // From bank p1 to bank p2 in 12 steps over (speed + 1) / 24 quarter notes; speed 0 is at once.
            const int from = values[0], to = values[1];
            const int speed = argumentAt (arguments, 2, 1);
            if (from < 0 || to < 0 || from >= 20 || to >= 20)
                return;
            const auto& a = graphics.banks[static_cast<std::size_t> (from)];
            const auto b = graphics.banks[static_cast<std::size_t> (to)];
            const double fadeTicks = speed <= 0 ? 0.0 : (speed + 1.0) * std::max (1, timing.timeBase) / 24.0;
            const auto start = tickNow();
            for (int stepIndex = 1; speed > 0 && stepIndex < 12; ++stepIndex)
            {
                GraphicsPalette colours {};
                for (std::size_t colour = 0; colour < colours.size(); ++colour)
                {
                    int mixed = 0;
                    for (int shift : { 8, 4, 0 })
                    {
                        const int ca = (a[colour] >> shift) & 15, cb = (b[colour] >> shift) & 15;
                        mixed |= (ca + (cb - ca) * stepIndex / 12) << shift;
                    }
                    colours[colour] = static_cast<std::uint16_t> (mixed);
                }
                showPalette (colours, secondsAt (start + fadeTicks * stepIndex / 12.0));
            }
            graphics.banks[0] = b;
            showPalette (b, secondsAt (start + fadeTicks));
        }
        else if (name == "@tcls")
        {
            const auto firstColumn = values.size() > 0 ? values[0] : 1;
            const auto firstRow = values.size() > 1 ? values[1] : 1;
            const auto lastColumn = values.size() > 2 ? values[2]
                                                       : static_cast<int> (WrdDisplayFrame::columns);
            const auto lastRow = values.size() > 3 ? values[3]
                                                    : static_cast<int> (WrdDisplayFrame::rows);
            const auto fillColour = values.size() > 4 ? std::clamp (values[4], 0, 47) : 23;
            screen.clearRange (firstColumn, firstRow, lastColumn, lastRow,
                               static_cast<std::uint8_t> (fillColour));
            changed = true;
        }
        else if (name == "@scroll")
        {
            screen.scroll (values);
            changed = true;
        }
        else if (name == "@esc")
        {
            screen.applyEscape (token.arguments);
            changed = true;
        }
        else if (name == "^tscrl")
        {
            screen.scroll ({ 1, 1, static_cast<int> (WrdDisplayFrame::columns),
                             static_cast<int> (WrdDisplayFrame::rows),
                             values.empty() ? 0 : values[0] });
            changed = true;
        }
        else if (name == "@end" || name == "@stop")
        {
            screen.textOn = false;
            changed = true;
        }
    }
};
}

double Timing::secondsAtTick (const std::int64_t tick) const noexcept
{
    if (tick <= 0 || segments.empty())
        return 0.0;

    const auto it = std::upper_bound (segments.begin(), segments.end(), tick,
        [] (const std::int64_t value, const TempoSegment& segment)
        {
            return value < segment.startTick;
        });
    const auto& segment = it == segments.begin() ? segments.front() : *(it - 1);
    return segment.startSeconds
         + static_cast<double> (tick - segment.startTick) * 60.0
           / (std::max (1.0, segment.bpm) * std::max (1, timeBase));
}

bool loadForRcp (const std::string& rcpPath,
                 const Timing& timing,
                 SequenceFile& destination,
                 std::string& warning)
{
    destination.wrdFrames.clear();
    destination.wrdBackgrounds.clear();
    destination.wrdPalettes.clear();
    destination.wrdFilePath.clear();
    destination.wrdParseError.clear();
    warning.clear();

    if (rcpPath.empty())
        return true;

    const auto path = findCompanion (rcpPath);
    if (path.empty())
        return true;

    std::string contents;
    if (! readFileContents (path, contents))
    {
        warning = "WRD companion could not be read: " + path;
        destination.wrdParseError = warning;
        return false;
    }

    std::vector<WrdToken> tokens;
    if (! parseWrdTokens (contents, tokens, warning))
    {
        if (warning.empty())
            warning = "WRD companion is empty: " + path;
        destination.wrdParseError = warning;
        return false;
    }

    WrdAssetStore assets { path, warning, {} };
    WrdPlayer player (timing, destination, assets);

    // Some MIMPI WRDs use a same-basename MAG without an explicit @MAG
    // command: it is shown at startup, with its own palette.
    const auto defaultMag = findMagCompanion (rcpPath);
    if (! defaultMag.empty())
        player.defaultMag = assets.loadPath (defaultMag);
    player.startup();

    for (const auto& token : tokens)
    {
        if (token.command)
        {
            player.apply (token);
            if (token.name == "@end" || token.name == "@stop")
                break;
        }
        else
        {
            player.screen.writeLyrics (token.text, ! token.continuing);
            player.changed = true;
        }

        if (! token.continuing)
        {
            player.flush();
            advanceWrdPosition (player.screen, timing);
        }
    }
    player.flush();

    auto& frames = player.frames;
    std::stable_sort (frames.begin(), frames.end(),
        [] (const WrdDisplayFrame& first, const WrdDisplayFrame& second)
        {
            return first.seconds < second.seconds;
        });

    std::vector<WrdDisplayFrame> compact;
    compact.reserve (frames.size());
    for (auto& frame : frames)
    {
        if (! std::isfinite (frame.seconds))
            continue;

        if (! compact.empty() && std::abs (compact.back().seconds - frame.seconds) < 1.0e-9)
            compact.back() = std::move (frame);
        else
            compact.push_back (std::move (frame));
    }

    destination.wrdFrames = std::move (compact);

    auto& palettes = destination.wrdPalettes;
    std::stable_sort (palettes.begin(), palettes.end(),
        [] (const WrdPalette& first, const WrdPalette& second) { return first.seconds < second.seconds; });
    std::vector<WrdPalette> compactPalettes;   // the last of equal times wins
    for (auto& palette : palettes)
    {
        if (! compactPalettes.empty() && std::abs (compactPalettes.back().seconds - palette.seconds) < 1.0e-9)
            compactPalettes.back() = palette;
        else
            compactPalettes.push_back (palette);
    }
    palettes = std::move (compactPalettes);
    destination.wrdFilePath = path;
    if (! warning.empty())
        destination.wrdParseError = warning;
    return true;
}
}
