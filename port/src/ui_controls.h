/* Mouse hit areas in the same 1280 x 720 space as PC SETTINGS. */
#pragma once
namespace menu {
constexpr float left_arrow = 648, right_arrow = 978, track_start = 680, track_end = 950;
enum class Slider { none, less, more, track };
inline Slider slider(float x)
{
    if (x >= left_arrow - 14 && x < left_arrow + 14) return Slider::less;
    if (x >= right_arrow - 14 && x < right_arrow + 14) return Slider::more;
    if (x >= left_arrow + 14 && x < right_arrow - 14) return Slider::track;
    return Slider::none;
}
inline int slider_value(float x, int lo, int hi, int step)
{
    if (x <= track_start) return lo;
    if (x >= track_end) return hi;
    const float f = (x - track_start) / (track_end - track_start);
    return lo + (int)(f * (hi - lo) / step + .5f) * step;
}

inline float choice_x(int i) { return i ? 760.f : 520.f; }
inline int choice(float x, float y)
{
    if (y >= 400 && y < 450)
        for (int i = 0; i < 2; i++)
            if (x >= choice_x(i) - 100 && x < choice_x(i) + 100) return i;
    return -1;
}

/* Ten letter columns, but only four commands on the bottom row. */
inline int keyboard_column(int column, int row, int dx)
{
    if (row != 4) return (column + dx + 10) % 10;
    const int command = (column * 2 / 5 + dx + 4) % 4;
    return command * 5 / 2 + 1;
}
}
