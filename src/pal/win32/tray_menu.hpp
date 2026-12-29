#pragma once

// Owner-drawn dark tray context menu (#471). Falls back to native menu under
// Windows high-contrast themes (`plain == true`).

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
    struct Song {
        std::wstring title;
        std::wstring artist;
    };

    TrayMenu(Song song, common::PlaybackState state, UINT dpi, bool plain);
    ~TrayMenu() = default;
    // The menu holds raw pointers into rows_.
    TrayMenu(const TrayMenu&) = delete;
    TrayMenu& operator=(const TrayMenu&) = delete;
    TrayMenu(TrayMenu&&) = delete;
    TrayMenu& operator=(TrayMenu&&) = delete;

    [[nodiscard]] HMENU handle() const noexcept { return menu_.get(); }

    // Handles WM_MEASUREITEM, WM_DRAWITEM, WM_ENTERIDLE, and WM_MENUCHAR.
    [[nodiscard]] std::optional<LRESULT> on_message(UINT message, WPARAM wparam, LPARAM lparam);

  private:
    enum class Kind : unsigned char { Song, Line, Item };
    struct Row {
        // Must be first: screen readers expect MSAAMENUINFO at itemData offset 0.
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
    std::array<Row, 8> rows_{};
    std::size_t count_ = 0;
    bool softened_ = false;
    // Destroy menu_ before the GDI objects it paints with.
    Font text_font_;
    Font bold_font_;
    Font icon_font_;
    Brush background_;
    Brush highlight_;
    Brush line_;
    MenuHandle menu_;
};

} // namespace am::pal
