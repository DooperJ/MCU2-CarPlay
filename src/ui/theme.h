#pragma once

#include "ui/canvas.h"

// The look shared by CarPlay's own pages and the other apps in the car (remote-link, model-manager).
namespace carplay::theme {

inline constexpr Color kText = rgb(0xF4F5F8);
inline constexpr Color kTextDim = rgb(0x9BA1AE);
inline constexpr Color kTextOff = rgb(0xF4F5F8, 0.35f);
inline constexpr Color kAccent = rgb(0x9A7BFF);
inline constexpr Color kAccentFrom = rgb(0x8F63FF);
inline constexpr Color kAccentTo = rgb(0x5E3BE8);
inline constexpr Color kGreen = rgb(0x3DDC84);
inline constexpr Color kAmber = rgb(0xF5B041);
inline constexpr Color kRed = rgb(0xF0565B);

inline constexpr Color kBackTop = rgb(0x171923);
inline constexpr Color kBackBottom = rgb(0x0C0D13);
inline constexpr Color kPanel = rgb(0x1A1C25);
inline constexpr Color kTile = rgb(0x282B37);
inline constexpr Color kTilePressed = rgb(0x353949);
inline constexpr Color kTileInset = rgb(0x1E202B);
inline constexpr Color kButton = rgb(0x262935);        // on the background
inline constexpr Color kRaised = rgb(0x3A3E4E);        // on a tile
inline constexpr Color kRaisedPressed = rgb(0x4A4F62);
inline constexpr Color kLine = rgb(0xFFFFFF, 0.08f);
inline constexpr Color kFrame = rgb(0xC6CAD6);         // drawn devices
inline constexpr Color kGlass = rgb(0x0D0F16);

// What is chosen among several. `unit` is the scale of the page.
inline void chosen(Canvas& c, const RectF& r, float radius, float unit) {
    c.round_rect(r, radius, kAccentTo.alpha(0.42f));
    c.round_rect_stroke(r, radius, 2.5f * unit, kAccent);
}

inline void toggle(Canvas& c, const RectF& r, bool on) {
    if (on) c.round_rect(r, r.h / 2, kAccentFrom, kAccentTo);
    else c.round_rect(r, r.h / 2, kRaisedPressed);
    c.circle(on ? r.right() - r.h / 2 : r.x + r.h / 2, r.cy(), r.h * 0.4f, rgb(0xFFFFFF));
}

} // namespace carplay::theme
