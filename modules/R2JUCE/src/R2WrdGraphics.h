#pragma once
// The graphics of a WRD script, kept as what the script draws rather than as
// pictures of the screen: the reader (R2WrdFile.cpp) records each drawing
// command with its time, and a display replays them on its own
// WrdGraphicsScreen. A script that redraws all the time (RNG04_GS.WRD's rain)
// then costs a few bytes a command, not a 640x400 page.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace r2juce
{
/** A MAG picture from a WRD: palette indices, where its header puts it, and its own palette (0xRGB). */
struct WrdImage
{
    int originX = 0;
    int originY = 0;
    int width = 0;    // from the 8-pixel column the origin is in
    int height = 0;
    std::vector<std::uint8_t> pixels;
    std::array<std::uint16_t, 16> palette {};
};

/** One drawing command, from `seconds` on. `args` are the command's own numbers. */
struct WrdGraphicsOp
{
    enum Kind : std::uint8_t
    {
        startup,   // both pages cleared, page 0 drawn on and shown, graphics on
        screen,    // @GSCREEN: args 0 = the page drawn on, 1 = the page shown
        display,   // @GON: args 0 = on
        clear,     // @GCLS: the page drawn on
        line,      // @GLINE (x1, y1, x2, y2, p1, sw, p2)
        circle,    // @GCIRCLE (x, y, r, p1, sw, p2)
        move,      // @GMOVE (x1, y1, x2, y2, xd, yd, from page, to page, sw)
        image      // @MAG: args 0 = WrdImage index, 1 = x, 2 = y
    };

    double seconds = 0.0;
    Kind kind = startup;
    std::array<int, 9> args {};
};

/**
    The PC-98 graphics screen as TiMidity++'s WRD tracer models it (x_wrdwindow.c):
    two 640x400 pages of 16-colour indices, the one drawn on and the one shown.
    The palette is not part of it (SequenceFile::wrdPalettes).
*/
class WrdGraphicsScreen
{
public:
    static constexpr int width = 640;
    static constexpr int height = 400;

    WrdGraphicsScreen() { reset(); }

    void reset()
    {
        for (auto& page : pages)
            page.assign (static_cast<std::size_t> (width * height), 0);
        active = shown = 0;
        on = true;
    }

    bool isOn() const noexcept { return on; }
    const std::uint8_t* shownPage() const noexcept { return pages[static_cast<std::size_t> (shown)].data(); }

    void apply (const WrdGraphicsOp& op, const std::vector<WrdImage>& images)
    {
        const auto& a = op.args;
        switch (op.kind)
        {
            case WrdGraphicsOp::startup: reset(); break;
            case WrdGraphicsOp::screen:  active = std::clamp (a[0], 0, 1); shown = std::clamp (a[1], 0, 1); break;
            case WrdGraphicsOp::display: on = a[0] != 0; break;
            case WrdGraphicsOp::clear:   std::fill (page().begin(), page().end(), 0); break;
            case WrdGraphicsOp::line:    gline (a[0], a[1], a[2], a[3], a[4], a[5], a[6]); break;
            case WrdGraphicsOp::circle:  circle (a[0], a[1], a[2], a[3], a[4], a[5]); break;
            case WrdGraphicsOp::move:    move (a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8]); break;
            case WrdGraphicsOp::image:
                if (a[0] >= 0 && static_cast<std::size_t> (a[0]) < images.size())
                    drawImage (images[static_cast<std::size_t> (a[0])], a[1], a[2]);
                break;
        }
    }

private:
    std::vector<std::uint8_t>& page() { return pages[static_cast<std::size_t> (active)]; }

    void plot (int x, int y, int colour)
    {
        if (x >= 0 && y >= 0 && x < width && y < height)
            page()[static_cast<std::size_t> (y * width + x)] = static_cast<std::uint8_t> (colour & 15);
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
    }

    // @MAG: at (x, y) on the page drawn on, from the origin's 8-pixel column.
    void drawImage (const WrdImage& image, int x, int y)
    {
        x -= image.originX % 8;
        for (int row = 0; row < image.height; ++row)
            for (int column = 0; column < image.width; ++column)
                plot (x + column, y + row, image.pixels[static_cast<std::size_t> (row * image.width + column)]);
    }

    std::array<std::vector<std::uint8_t>, 2> pages;
    int active = 0;
    int shown = 0;
    bool on = true;
};
}
