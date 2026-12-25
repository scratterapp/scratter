#include "tray_menu.hpp"

#include "notify_icon_internal.hpp"

#include <dwmapi.h>

#include <algorithm>
#include <string_view>
#include <utility>

namespace am::pal {
namespace {

// The window's own colors (src/client/theme.hpp), which this can't include.
constexpr COLORREF kBackground = RGB(0x18, 0x1B, 0x18);
constexpr COLORREF kHighlight = RGB(0x2F, 0x36, 0x2F); // a step over kRaised, to show on a menu
constexpr COLORREF kText = RGB(0xF2, 0xF5, 0xF0);
constexpr COLORREF kTextDim = RGB(0x8F, 0x98, 0x8D);

// Sizes in pixels at 96 DPI.
constexpr int kItemHeight = 34;
constexpr int kSongHeight = 52;
constexpr int kLineHeight = 9;
constexpr int kPad = 14;       // from the menu's edge to what's in it
constexpr int kIconWidth = 28; // the icon and the space after it
constexpr int kMinWidth = 200;
constexpr int kMaxWidth = 300; // a longer title ends in an ellipsis

// Glyphs of Segoe MDL2 Assets, the icon font that comes with Windows 10 and 11.
wchar_t icon_of(TrayAction action, common::PlaybackState state) {
    switch (action) {
    case TrayAction::PlayPause:
        return state == common::PlaybackState::Playing || state == common::PlaybackState::Buffering
                   ? wchar_t{0xE769}  // Pause
                   : wchar_t{0xE768}; // Play
    case TrayAction::Next:
        return wchar_t{0xE893};
    case TrayAction::Previous:
        return wchar_t{0xE892};
    case TrayAction::Open:
        return wchar_t{0xE8A7}; // OpenInNewWindow
    case TrayAction::Quit:
        return wchar_t{0xE7E8}; // PowerButton
    }
    return 0;
}

HFONT make_font(const wchar_t* face, int height, int weight) {
    return ::CreateFontW(-height, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                         OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                         DEFAULT_PITCH | FF_DONTCARE, face);
}

// `label` as Windows' own menu shows it unchanged: there, one & underlines the
// letter after it and doesn't show itself.
std::wstring with_ampersands(const std::wstring& label) {
    std::wstring text;
    for (const wchar_t c : label) {
        text += c;
        if (c == L'&') {
            text += c;
        }
    }
    return text;
}

// Rounds the menu's corners and gives it an edge in our colors. Windows 11 only:
// Windows 10 doesn't know these and keeps its square menu.
void soften_edges(HWND menu_window) {
    const DWM_WINDOW_CORNER_PREFERENCE corners = DWMWCP_ROUND;
    ::DwmSetWindowAttribute(menu_window, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners));
    const COLORREF edge = kHighlight;
    ::DwmSetWindowAttribute(menu_window, DWMWA_BORDER_COLOR, &edge, sizeof(edge));
}

} // namespace

TrayMenu::TrayMenu(Song song, common::PlaybackState state, UINT dpi, bool plain)
    : song_(std::move(song)), dpi_(dpi == 0 ? USER_DEFAULT_SCREEN_DPI : dpi), plain_(plain),
      text_font_(make_font(L"Segoe UI", px(14), FW_NORMAL)),
      bold_font_(make_font(L"Segoe UI", px(14), FW_SEMIBOLD)),
      icon_font_(make_font(L"Segoe MDL2 Assets", px(14), FW_NORMAL)),
      background_(::CreateSolidBrush(kBackground)), highlight_(::CreateSolidBrush(kHighlight)),
      line_(::CreateSolidBrush(kHighlight)), menu_(::CreatePopupMenu()) {
    if (!menu_) {
        return;
    }
    if (song_.title.empty()) {
        song_.title = song_.artist.empty() ? L"Nothing playing" : std::exchange(song_.artist, {});
    }
    add({.kind = Kind::Song,
         .label = song_.artist.empty() ? song_.title : song_.title + L", " + song_.artist});
    add({.kind = Kind::Line});
    for (const TrayAction action : notify_icon::kMenu) {
        if (action == TrayAction::Open) {
            add({.kind = Kind::Line});
        }
        const std::string label = tray_menu_label(action, state);
        add({.icon = icon_of(action, state),
             .id = notify_icon::menu_id(action),
             .label = std::wstring(label.begin(), label.end())}); // plain ASCII
    }
    if (!plain_) {
        MENUINFO info{};
        info.cbSize = sizeof(info);
        info.fMask = MIM_BACKGROUND;
        info.hbrBack = background_.get();
        ::SetMenuInfo(menu_.get(), &info);
    }
}

int TrayMenu::px(int at_96) const noexcept {
    return ::MulDiv(at_96, static_cast<int>(dpi_), USER_DEFAULT_SCREEN_DPI);
}

void TrayMenu::add(Row row) {
    Row& kept = rows_[count_++]; // the constructor adds eight at most
    kept = std::move(row);
    kept.spoken.dwMSAASignature = MSAA_MENU_SIG;
    kept.spoken.cchWText = static_cast<DWORD>(kept.label.size());
    kept.spoken.pszWText = kept.label.data();
    UINT look = kept.kind == Kind::Line ? MF_SEPARATOR : MF_STRING;
    if (kept.kind == Kind::Song) {
        look |= MF_DISABLED;
    }
    if (plain_) {
        ::AppendMenuW(menu_.get(), look, kept.id, with_ampersands(kept.label).c_str());
    } else {
        ::AppendMenuW(menu_.get(), look | MF_OWNERDRAW, kept.id,
                      reinterpret_cast<const wchar_t*>(&kept));
    }
}

std::optional<LRESULT> TrayMenu::on_message(UINT message, WPARAM wparam, LPARAM lparam) {
    if (plain_) {
        return std::nullopt;
    }
    switch (message) {
    case WM_MEASUREITEM: {
        auto& item = *reinterpret_cast<MEASUREITEMSTRUCT*>(lparam);
        if (item.CtlType != ODT_MENU) {
            return std::nullopt;
        }
        measure(item);
        return TRUE;
    }
    case WM_DRAWITEM: {
        const auto& item = *reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
        if (item.CtlType != ODT_MENU) {
            return std::nullopt;
        }
        draw(item);
        return TRUE;
    }
    case WM_ENTERIDLE:
        // The menu is up and waits: the one message that says which window it is.
        if (wparam == MSGF_MENU && !softened_) {
            softened_ = true;
            soften_edges(reinterpret_cast<HWND>(lparam));
        }
        return 0;
    case WM_MENUCHAR:
        return letter(static_cast<wchar_t>(LOWORD(wparam)));
    default:
        return std::nullopt;
    }
}

int TrayMenu::text_width(HFONT font, const std::wstring& text) const {
    const HDC dc = ::CreateCompatibleDC(nullptr);
    if (dc == nullptr) {
        return 0;
    }
    const HGDIOBJ before = ::SelectObject(dc, font);
    SIZE size{};
    ::GetTextExtentPoint32W(dc, text.c_str(), static_cast<int>(text.size()), &size);
    ::SelectObject(dc, before);
    ::DeleteDC(dc);
    return size.cx;
}

void TrayMenu::measure(MEASUREITEMSTRUCT& item) const {
    const Row& row = *reinterpret_cast<const Row*>(item.itemData);
    int width = 0;
    int height = 0;
    switch (row.kind) {
    case Kind::Song:
        width = std::max(text_width(bold_font_.get(), song_.title),
                         text_width(text_font_.get(), song_.artist));
        // One line of text needs less room than two.
        height = song_.artist.empty() ? kItemHeight : kSongHeight;
        break;
    case Kind::Line:
        height = kLineHeight;
        break;
    case Kind::Item:
        width = px(kIconWidth) + text_width(text_font_.get(), row.label);
        height = kItemHeight;
        break;
    }
    // Windows adds the width of a check mark to what it's told.
    const int check = ::GetSystemMetricsForDpi(SM_CXMENUCHECK, dpi_);
    width = std::clamp(width + px(kPad) * 2, px(kMinWidth), px(kMaxWidth)) - check;
    item.itemWidth = static_cast<UINT>(std::max(width, 0));
    item.itemHeight = static_cast<UINT>(px(height));
}

void TrayMenu::draw(const DRAWITEMSTRUCT& item) const {
    const Row& row = *reinterpret_cast<const Row*>(item.itemData);
    const HDC dc = item.hDC;
    const int saved = ::SaveDC(dc);
    RECT area = item.rcItem;
    ::FillRect(dc, &area, background_.get());
    ::SetBkMode(dc, TRANSPARENT);
    RECT inside{area.left + px(kPad), area.top, area.right - px(kPad), area.bottom};
    constexpr UINT kOneLine = DT_LEFT | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS;

    // The song too: the arrow keys stop on it, though it can't be picked.
    if ((item.itemState & ODS_SELECTED) != 0 && row.kind != Kind::Line) {
        ::SelectObject(dc, highlight_.get());
        ::SelectObject(dc, ::GetStockObject(NULL_PEN));
        const int inset = px(4);
        const int corner = px(8);
        ::RoundRect(dc, area.left + inset, area.top + px(1), area.right - inset + 1,
                    area.bottom - px(1) + 1, corner, corner);
    }

    switch (row.kind) {
    case Kind::Song: {
        ::SelectObject(dc, bold_font_.get());
        ::SetTextColor(dc, kText);
        if (song_.artist.empty()) {
            ::DrawTextW(dc, song_.title.c_str(), -1, &inside, kOneLine | DT_VCENTER);
            break;
        }
        const int middle = (area.top + area.bottom) / 2;
        RECT upper{inside.left, area.top, inside.right, middle};
        RECT lower{inside.left, middle + px(1), inside.right, area.bottom};
        ::DrawTextW(dc, song_.title.c_str(), -1, &upper, kOneLine | DT_BOTTOM);
        ::SelectObject(dc, text_font_.get());
        ::SetTextColor(dc, kTextDim);
        ::DrawTextW(dc, song_.artist.c_str(), -1, &lower, kOneLine | DT_TOP);
        break;
    }
    case Kind::Line: {
        const int y = (area.top + area.bottom) / 2;
        const RECT rule{inside.left, y, inside.right, y + std::max(px(1), 1)};
        ::FillRect(dc, &rule, line_.get());
        break;
    }
    case Kind::Item: {
        ::SetTextColor(dc, kText);
        ::SelectObject(dc, icon_font_.get());
        ::DrawTextW(dc, &row.icon, 1, &inside, kOneLine | DT_VCENTER);
        inside.left += px(kIconWidth);
        ::SelectObject(dc, text_font_.get());
        ::DrawTextW(dc, row.label.c_str(), -1, &inside, kOneLine | DT_VCENTER);
        break;
    }
    }
    ::RestoreDC(dc, saved);
}

// What Windows does for items it draws itself: the only item starting with the
// letter is picked, and with more than one, the next of them is highlighted.
LRESULT TrayMenu::letter(wchar_t typed) const {
    const auto upper = [](wchar_t c) { return c >= L'a' && c <= L'z' ? c - L'a' + L'A' : c + 0; };
    std::size_t lit = count_;
    std::size_t matches = 0;
    for (std::size_t i = 0; i < count_; ++i) {
        const UINT state = ::GetMenuState(menu_.get(), static_cast<UINT>(i), MF_BYPOSITION);
        if (state != ~0U && (state & MF_HILITE) != 0) {
            lit = i;
        }
        if (rows_[i].kind == Kind::Item && upper(rows_[i].label[0]) == upper(typed)) {
            ++matches;
        }
    }
    if (matches == 0) {
        return MAKELRESULT(0, MNC_IGNORE);
    }
    const std::size_t from = lit == count_ ? 0 : lit + 1;
    for (std::size_t step = 0; step < count_; ++step) {
        const std::size_t i = (from + step) % count_;
        if (rows_[i].kind == Kind::Item && upper(rows_[i].label[0]) == upper(typed)) {
            return MAKELRESULT(i, matches == 1 ? MNC_EXECUTE : MNC_SELECT);
        }
    }
    return MAKELRESULT(0, MNC_IGNORE);
}

} // namespace am::pal
