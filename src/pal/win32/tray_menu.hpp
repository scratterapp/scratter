#pragma once

// The tray icon's menu (notify_icon.cpp), drawn by us (#471): dark like the
// window, with what's playing at the top and an icon on each item.
//
// It's still a real Windows menu with owner-drawn items, so Windows does the
// rest as before: opening it at the icon, the keyboard, closing on a click
// elsewhere, and reading it out. Windows asks the window that opened the menu
// for each item's size and picture, so that window passes its messages to
// on_message() while the menu is open.
//
// With one of Windows' contrast themes on, nothing is drawn by us: the menu is
// the plain one, in the colors the user picked.

#include "tray_icon.hpp"

#include <windows.h>

#include <oleacc.h>

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>

namespace am::pal {

class TrayMenu {
  public:
    // What's playing. Both empty: "Nothing playing".
    struct Song {
        std::wstring title;
        std::wstring artist;
    };

    // `dpi` is that of the screen the menu opens on. `plain` leaves the look to
    // Windows.
    TrayMenu(Song song, common::PlaybackState state, UINT dpi, bool plain);
    ~TrayMenu() = default;
    // The menu holds pointers to `rows_`.
    TrayMenu(const TrayMenu&) = delete;
    TrayMenu& operator=(const TrayMenu&) = delete;
    TrayMenu(TrayMenu&&) = delete;
    TrayMenu& operator=(TrayMenu&&) = delete;

    // Null when Windows wouldn't make one.
    [[nodiscard]] HMENU handle() const noexcept { return menu_.get(); }

    // The answer to a message of ours: WM_MEASUREITEM and WM_DRAWITEM,
    // WM_ENTERIDLE for the corners, and WM_MENUCHAR, which stands in for the
    // first-letter keys Windows only does for items it draws. Nothing for any
    // other.
    [[nodiscard]] std::optional<LRESULT> on_message(UINT message, WPARAM wparam, LPARAM lparam);

  private:
    enum class Kind : unsigned char { Song, Line, Item };
    struct Row {
        // First, where screen readers look for a drawn item's words.
        MSAAMENUINFO spoken{};
        Kind kind = Kind::Item;
        wchar_t icon = 0;
        unsigned id = 0;
        std::wstring label;
    };

    struct MenuDeleter {
        void operator()(HMENU menu) const noexcept { ::DestroyMenu(menu); }
    };
    struct ObjectDeleter {
        void operator()(HGDIOBJ object) const noexcept { ::DeleteObject(object); }
    };
    using MenuHandle = std::unique_ptr<std::remove_pointer_t<HMENU>, MenuDeleter>;
    using Font = std::unique_ptr<std::remove_pointer_t<HFONT>, ObjectDeleter>;
    using Brush = std::unique_ptr<std::remove_pointer_t<HBRUSH>, ObjectDeleter>;

    [[nodiscard]] int px(int at_96) const noexcept;
    [[nodiscard]] int text_width(HFONT font, const std::wstring& text) const;
    void add(Row row);
    void measure(MEASUREITEMSTRUCT& item) const;
    void draw(const DRAWITEMSTRUCT& item) const;
    [[nodiscard]] LRESULT letter(wchar_t typed) const;

    Song song_;
    UINT dpi_;
    bool plain_;
    std::array<Row, 8> rows_{}; // the song, two lines and five items
    std::size_t count_ = 0;
    bool softened_ = false; // soften_edges() has run on the menu's window
    // The menu goes first: it's drawn with the rest.
    Font text_font_;
    Font bold_font_;
    Font icon_font_;
    Brush background_;
    Brush highlight_;
    Brush line_;
    MenuHandle menu_;
};

} // namespace am::pal
