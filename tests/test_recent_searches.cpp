// The last searches (src/client/recent_searches.hpp, #483), and their file.

#include "client/recent_searches.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <optional>
#include <random>
#include <string>
#include <system_error>
#include <vector>

namespace {

using am::client::load_recent_searches;
using am::client::recent_searches_file;
using am::client::RecentSearches;
using am::client::RecentSearchesKeeper;
using am::client::save_recent_searches;
using Terms = std::vector<std::string>;

} // namespace

TEST_CASE("the newest search is first, and the same words are there once", "[recent_searches]") {
    RecentSearches recent;
    recent.add("daft punk");
    recent.add("  hallway \n");
    recent.add("   ");
    recent.add("");
    CHECK(recent.terms() == Terms{"hallway", "daft punk"});
    recent.add("Daft Punk"); // moves up, as typed now
    CHECK(recent.terms() == Terms{"Daft Punk", "hallway"});
    recent.add(recent.terms()[1]);
    CHECK(recent.terms() == Terms{"hallway", "Daft Punk"});
}

TEST_CASE("only the last ten are kept", "[recent_searches]") {
    RecentSearches recent;
    for (int i = 0; i < 12; ++i) {
        recent.add("search " + std::to_string(i));
    }
    REQUIRE(recent.terms().size() == RecentSearches::kMost);
    CHECK(recent.terms().front() == "search 11");
    CHECK(recent.terms().back() == "search 2");
}

TEST_CASE("one search can be removed, or all of them", "[recent_searches]") {
    RecentSearches recent;
    recent.add("a");
    recent.add("b");
    recent.add("c");
    recent.remove(1);
    CHECK(recent.terms() == Terms{"c", "a"});
    recent.remove(2); // past the end
    CHECK(recent.terms() == Terms{"c", "a"});
    recent.clear();
    CHECK(recent.terms().empty());
}

TEST_CASE("an edited file is read as far as it makes sense", "[recent_searches]") {
    CHECK(RecentSearches::from_text("").terms().empty());
    CHECK(RecentSearches::from_text("\n\r\n \n").terms().empty());
    CHECK(RecentSearches::from_text("one\r\ntwo\n\nONE\nthree").terms() ==
          Terms{"one", "two", "three"});
    CHECK(RecentSearches::from_text(std::string(300, 'x') + "\nok\n").terms() == Terms{"ok"});
}

TEST_CASE("recent searches survive being saved and read", "[recent_searches]") {
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() /
        ("am-recent-searches-" + std::to_string(std::random_device{}()));
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    REQUIRE_FALSE(error);

    CHECK(load_recent_searches(folder).terms().empty()); // no file yet
    RecentSearches recent;
    for (std::size_t i = 0; i < RecentSearches::kMost; ++i) { // as big as it gets
        recent.add(std::string(RecentSearches::kLongest - 1, 'x') + std::to_string(i));
    }
    recent.add("Bj\xC3\xB6rk");
    CHECK(save_recent_searches(folder, recent).has_value());
    CHECK(load_recent_searches(folder) == recent);

    // Clearing leaves none of the words on disk.
    recent.clear();
    CHECK(save_recent_searches(folder, recent).has_value());
    CHECK(std::filesystem::file_size(recent_searches_file(folder), error) == 0);
    CHECK_FALSE(std::filesystem::exists(folder / "recent-searches.txt.new"));

    CHECK_FALSE(save_recent_searches(folder / "gone", recent).has_value());
    std::filesystem::remove_all(folder, error);
}

TEST_CASE("a clear that couldn't be saved is saved at quit", "[recent_searches]") {
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() /
        ("am-recent-searches-" + std::to_string(std::random_device{}()));
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    REQUIRE_FALSE(error);

    RecentSearchesKeeper keeper{folder};
    RecentSearches recent = keeper.load();
    recent.add("hallway");
    keeper.update(recent);
    REQUIRE(load_recent_searches(folder) == recent);

    // A folder where the new file goes, so it can't be written.
    const std::filesystem::path in_the_way = folder / "recent-searches.txt.new";
    std::filesystem::create_directories(in_the_way / "full", error);
    REQUIRE_FALSE(error);
    recent.clear();
    keeper.update(recent);
    CHECK(load_recent_searches(folder).terms() == Terms{"hallway"}); // it failed

    std::filesystem::remove_all(in_the_way, error);
    REQUIRE_FALSE(error);
    keeper.update(recent); // not at every frame
    CHECK(load_recent_searches(folder).terms() == Terms{"hallway"});
    keeper.flush(recent);
    CHECK(RecentSearchesKeeper{folder}.load().terms().empty());

    std::filesystem::remove_all(folder, error);
}

TEST_CASE("a second clear is saved after the first couldn't be", "[recent_searches]") {
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() / "am_recent_searches_clear_again";
    std::error_code error;
    std::filesystem::remove_all(folder, error);
    std::filesystem::create_directories(folder, error);
    REQUIRE_FALSE(error);
    RecentSearchesKeeper keeper{folder};
    RecentSearches searched = keeper.load();
    searched.add("hallway");
    keeper.update(searched);
    REQUIRE(load_recent_searches(folder) == searched);

    const std::filesystem::path in_the_way = folder / "recent-searches.txt.new";
    std::filesystem::create_directories(in_the_way / "full", error);
    REQUIRE_FALSE(error);
    keeper.update({});
    keeper.update(searched); // the same search again
    std::filesystem::remove_all(in_the_way, error);
    REQUIRE_FALSE(error);
    keeper.update({});
    CHECK(load_recent_searches(folder).terms().empty());

    std::filesystem::remove_all(folder, error);
}

TEST_CASE("without a settings folder nothing is kept", "[recent_searches]") {
    RecentSearchesKeeper keeper{std::nullopt};
    RecentSearches recent = keeper.load();
    recent.add("hallway");
    keeper.update(recent);
    keeper.flush(recent);
    CHECK(keeper.load().terms().empty());
}
