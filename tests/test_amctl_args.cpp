// amctl's argument parsing (tools/amctl/amctl_args.hpp). Talking to a real
// daemon is covered in test_daemon.cpp.

#include "amctl/amctl_args.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <initializer_list>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {

using am::amctl::Command;
using am::amctl::Coverage;
using am::amctl::parse_arguments;
using am::common::Opcode;

auto parse(std::initializer_list<std::string_view> words) {
    const std::vector<std::string_view> args(words);
    return parse_arguments(args);
}

} // namespace

TEST_CASE("each command parses", "[amctl]") {
    CHECK(parse({"play"})->command == Command::Play);
    CHECK(parse({"pause"})->command == Command::Pause);
    CHECK(parse({"stop"})->command == Command::Stop);
    CHECK(parse({"toggle"})->command == Command::Toggle);
    CHECK(parse({"ping"})->command == Command::Ping);
    CHECK(parse({"status"})->command == Command::Status);
    CHECK(parse({"watch"})->command == Command::Watch);
    CHECK(parse({"next"})->command == Command::Next);
    CHECK(parse({"previous"})->command == Command::Previous);
    CHECK(parse({"queue"})->command == Command::ShowQueue);
    CHECK(parse({"auth"})->command == Command::Auth);

    const auto volume = parse({"volume", "30"});
    REQUIRE(volume.has_value());
    CHECK(volume->command == Command::Volume);
    CHECK(volume->volume_percent == 30);
}

TEST_CASE("volume accepts 0 to 100 and nothing else", "[amctl]") {
    CHECK(parse({"volume", "0"})->volume_percent == 0);
    CHECK(parse({"volume", "100"})->volume_percent == 100);

    CHECK_FALSE(parse({"volume"}).has_value());
    CHECK_FALSE(parse({"volume", "101"}).has_value());
    CHECK_FALSE(parse({"volume", "50%"}).has_value());
    CHECK_FALSE(parse({"volume", "loud"}).has_value());
    CHECK_FALSE(parse({"volume", ""}).has_value());
    CHECK_FALSE(parse({"volume", " 5"}).has_value());
    CHECK_FALSE(parse({"volume", "99999999999999999999"}).has_value());
}

TEST_CASE("volume with a sign changes it and stops at both ends", "[amctl]") {
    const auto target = [](std::string_view text, std::uint8_t now) {
        const auto parsed = parse({"volume", text});
        REQUIRE(parsed.has_value());
        return int{am::amctl::volume_target(*parsed, now)};
    };
    CHECK(target("+5", 30) == 35);
    CHECK(target("-5", 30) == 25);
    CHECK(target("+0", 30) == 30);
    CHECK(target("+5", 98) == 100);
    CHECK(target("-5", 3) == 0);
    CHECK(target("+100", 100) == 100);
    CHECK(target("-100", 100) == 0);
    CHECK(target("40", 30) == 40); // no sign: what it's set to

    for (const std::string_view bad : {"+", "-", "+-5", "--5", "+101", "-101", "+5%", "+ 5"}) {
        CAPTURE(bad);
        CHECK_FALSE(parse({"volume", bad}).has_value());
    }
}

TEST_CASE("the daemon name defaults to the real one and --name changes it", "[amctl]") {
    CHECK(parse({"play"})->name == am::common::kDaemonName);

    const auto named = parse({"--name", "test-daemon", "pause"});
    REQUIRE(named.has_value());
    CHECK(named->name == "test-daemon");
    CHECK(named->command == Command::Pause);

    CHECK_FALSE(parse({"--name"}).has_value());
    CHECK_FALSE(parse({"--name", "", "play"}).has_value());
    CHECK_FALSE(parse({"--name", "test-daemon"}).has_value()); // no command
}

TEST_CASE("help is a command, spelled three ways", "[amctl]") {
    for (const std::string_view word : {"help", "--help", "-h"}) {
        CAPTURE(word);
        CHECK(parse({word})->command == Command::Help);
        CHECK(parse({"--name", "test-daemon", word})->command == Command::Help);
        CHECK_FALSE(parse({word, "play"}).has_value());
        CHECK(am::amctl::kUsage.contains(word));
    }
}

TEST_CASE("bad command lines are refused with a reason", "[amctl]") {
    const auto empty = parse({});
    REQUIRE_FALSE(empty.has_value());
    CHECK(empty.error() == "no command given");

    const auto unknown = parse({"skip"});
    REQUIRE_FALSE(unknown.has_value());
    CHECK(unknown.error() == "unknown command \"skip\"");

    CHECK_FALSE(parse({"play", "now"}).has_value());
    CHECK_FALSE(parse({"volume", "30", "40"}).has_value());
    CHECK_FALSE(parse({"pause", "--name", "x"}).has_value()); // --name goes first
}

TEST_CASE("status, current, watch and queue take --json and nothing else", "[amctl]") {
    CHECK_FALSE(parse({"status"})->json);
    CHECK(parse({"status", "--json"})->json);
    CHECK(parse({"watch", "--json"})->json);
    CHECK_FALSE(parse({"current"})->json);
    CHECK(parse({"current", "--json"})->json);
    CHECK(parse({"current", "--json"})->command == Command::Current);
    CHECK(parse({"watch", "--json"})->command == Command::Watch);

    CHECK_FALSE(parse({"status", "--yaml"}).has_value());
    CHECK_FALSE(parse({"status", "--json", "--json"}).has_value());
    CHECK_FALSE(parse({"play", "--json"}).has_value());

    CHECK_FALSE(parse({"queue"})->json);
    CHECK(parse({"queue", "--json"})->json);
    CHECK(parse({"queue", "--json"})->command == Command::ShowQueue);
    CHECK_FALSE(parse({"queue", "--json", "tone"}).has_value());
    CHECK_FALSE(parse({"queue", "tone", "--json"}).has_value());
    CHECK_FALSE(parse({"queue", "add", "--json"}).has_value());
}

// coverage() itself is checked against a running daemon in test_daemon.cpp.
// This half only checks that the commands it names are real ones.
TEST_CASE("every request amctl claims to send has a command that parses", "[amctl]") {
    for (unsigned byte = 0; byte <= 0xFF; ++byte) {
        const auto opcode = static_cast<Opcode>(byte);
        if (!am::common::is_known_opcode(opcode)) {
            continue;
        }
        const Coverage c = am::amctl::coverage(opcode);
        if (c.kind != Coverage::Kind::Command) {
            CHECK(c.command.empty());
            continue;
        }
        INFO("opcode 0x" << std::hex << byte << ", command " << std::string(c.command));
        auto parsed = c.command == "volume"        ? parse({c.command, "50"})
                      : c.command == "load"        ? parse({c.command, "tone"})
                      : c.command == "seek"        ? parse({c.command, "1:23"})
                      : c.command == "queue"       ? parse({c.command, "tone"})
                      : c.command == "queue add"   ? parse({"queue", "add", "tone"})
                      : c.command == "queue show"  ? parse({"queue"})
                      : c.command == "queue next"  ? parse({"queue", "next", "tone"})
                      : c.command == "queue clear" ? parse({"queue", "clear"})
                      : c.command == "queue move"  ? parse({"queue", "move", "1", "2"})
                      : c.command == "queue remove" || c.command == "queue play"
                          ? parse({"queue", c.command.substr(6), "1"})
                      : c.command == "shuffle" || c.command == "autoplay" ? parse({c.command, "on"})
                      : c.command == "station" ? parse({c.command, "ra.1"})
                      : c.command == "repeat"  ? parse({c.command, "all"})
                                               : parse({c.command});
        CHECK(parsed.has_value());
    }
}

TEST_CASE("load takes one of the three test sources", "[amctl]") {
    using am::common::TrackSource;
    CHECK(parse({"load", "tone"})->source == TrackSource::Tone);
    CHECK(parse({"load", "clear-film"})->source == TrackSource::ClearFilm);
    CHECK(parse({"load", "widevine-film"})->source == TrackSource::WidevineFilm);
    CHECK(parse({"load", "tone"})->command == Command::Load);

    CHECK_FALSE(parse({"load"}).has_value());
    CHECK_FALSE(parse({"load", "film"}).has_value());
    CHECK_FALSE(parse({"load", "Tone"}).has_value());
    CHECK_FALSE(parse({"load", "tone", "extra"}).has_value());
    CHECK(parse({"load", "tone"})->catalog_id == 0);
}

TEST_CASE("load song takes an Apple Music catalog id", "[amctl]") {
    using am::common::TrackSource;
    const auto song = parse({"load", "song", "1440833098"});
    REQUIRE(song.has_value());
    CHECK(song->command == Command::Load);
    CHECK(song->source == TrackSource::Catalog);
    CHECK(song->catalog_id == 1440833098);
    CHECK(parse({"load", "song", "18446744073709551615"})->catalog_id == UINT64_MAX);
    CHECK(parse({"--name", "x", "load", "song", "1"})->catalog_id == 1);

    CHECK_FALSE(parse({"load", "song"}).has_value());
    CHECK_FALSE(parse({"load", "song", "0"}).has_value()); // Apple's ids start at 1
    CHECK_FALSE(parse({"load", "song", ""}).has_value());
    CHECK_FALSE(parse({"load", "song", "-5"}).has_value());
    CHECK_FALSE(parse({"load", "song", "+5"}).has_value());
    CHECK_FALSE(parse({"load", "song", "12ab"}).has_value());
    CHECK_FALSE(parse({"load", "song", "i.abc123"}).has_value()); // a library id, not a catalog one
    CHECK_FALSE(parse({"load", "song", "18446744073709551616"}).has_value()); // 2^64
    CHECK_FALSE(parse({"load", "song", "1", "2"}).has_value());
    CHECK_FALSE(parse({"load", "1440833098"}).has_value()); // needs the word song
}

static_assert(am::amctl::source_name(am::common::TrackSource::Catalog) == "song");
static_assert(am::amctl::source_name(am::common::TrackSource::None) == "none");

TEST_CASE("the help says the films and songs need CEF", "[amctl]") {
    CHECK(am::amctl::kUsage.find("(the films and songs need a daemon built with CEF)") !=
          std::string_view::npos);
}

TEST_CASE("a refused load or queue says what CEF has to do with it", "[amctl]") {
    using am::amctl::answer_text;
    using am::common::CommandStatus;
    // A load, or a queue that starts something new, is refused NotSupported
    // by a daemon built without CEF, and Failed when CEF won't start.
    for (const Command command : {Command::Load, Command::ReplaceQueue}) {
        CHECK(answer_text(command, CommandStatus::NotSupported) ==
              "this daemon was built without CEF, so it can only play the tone");
        CHECK(answer_text(command, CommandStatus::Failed) ==
              "the daemon couldn't start its browser");
        CHECK(answer_text(command, CommandStatus::Ok) == "ok");
        CHECK(answer_text(command, CommandStatus::BadRequest) ==
              "the daemon didn't understand the request");
    }
}

TEST_CASE("other refusals keep their words", "[amctl]") {
    using am::amctl::answer_text;
    using am::common::CommandStatus;
    CHECK(answer_text(Command::Seek, CommandStatus::NotSupported) ==
          "nothing is loaded, or what plays has no length to seek in");
    CHECK(answer_text(Command::Next, CommandStatus::Failed) ==
          "nothing is loaded, or the daemon couldn't start its browser");
    CHECK(answer_text(Command::Previous, CommandStatus::Failed) ==
          "nothing is loaded, or the daemon couldn't start its browser");
    CHECK(answer_text(Command::AppendToQueue, CommandStatus::Failed) ==
          "the queue would be too long, or the daemon couldn't start its browser");
    CHECK(answer_text(Command::AppendToQueue, CommandStatus::NotSupported) ==
          "this daemon was built without CEF, so it can only play the tone");
    CHECK(answer_text(Command::QueueNext, CommandStatus::Failed) ==
          "the queue would be too long, or the daemon couldn't start its browser");
    for (const Command command : {Command::QueueRemove, Command::QueueMove, Command::QueuePlay}) {
        CHECK(answer_text(command, CommandStatus::Failed) ==
              "the queue has just changed, or the daemon couldn't start its browser");
        CHECK(answer_text(command, CommandStatus::BadRequest) == "the queue has no such item");
        CHECK(answer_text(command, CommandStatus::Ok) == "ok");
    }
    CHECK(answer_text(Command::Pause, CommandStatus::NotSupported) ==
          "the daemon can't do that yet");
    CHECK(answer_text(Command::Volume, CommandStatus::Failed) == "the daemon tried and failed");
}

static_assert(am::amctl::answer_text(Command::Load, am::common::CommandStatus::Failed) ==
              "the daemon couldn't start its browser");
static_assert(am::amctl::answer_text(Command::Play, am::common::CommandStatus::Failed) ==
              am::amctl::status_name(am::common::CommandStatus::Failed));

TEST_CASE("seek takes a time, or a jump forward or back", "[amctl]") {
    const auto to = parse({"seek", "1:23"});
    REQUIRE(to.has_value());
    CHECK(to->command == Command::Seek);
    CHECK(to->seek_seconds == 83);
    CHECK(to->seek_direction == 0);

    CHECK(parse({"seek", "83"})->seek_seconds == 83);
    CHECK(parse({"seek", "0"})->seek_seconds == 0);
    CHECK(parse({"seek", "1:02:03"})->seek_seconds == 3723);
    CHECK(parse({"seek", "12:00"})->seek_seconds == 720);

    const auto forward = parse({"seek", "+10"});
    REQUIRE(forward.has_value());
    CHECK(forward->seek_seconds == 10);
    CHECK(forward->seek_direction == 1);
    const auto back = parse({"seek", "-1:30"});
    REQUIRE(back.has_value());
    CHECK(back->seek_seconds == 90);
    CHECK(back->seek_direction == -1);

    CHECK_FALSE(parse({"seek"}).has_value());
    CHECK_FALSE(parse({"seek", ""}).has_value());
    CHECK_FALSE(parse({"seek", "+"}).has_value());
    CHECK_FALSE(parse({"seek", "1:5"}).has_value());  // a typo, not 1:05
    CHECK_FALSE(parse({"seek", "1:75"}).has_value()); // seconds go to 59
    CHECK_FALSE(parse({"seek", "1::23"}).has_value());
    CHECK_FALSE(parse({"seek", "1:23:"}).has_value());
    CHECK_FALSE(parse({"seek", "1:00:00:00"}).has_value());
    CHECK_FALSE(parse({"seek", "+-5"}).has_value());
    CHECK_FALSE(parse({"seek", "1.5"}).has_value());
    CHECK_FALSE(parse({"seek", "soon"}).has_value());
    CHECK_FALSE(parse({"seek", "99999999999999999999"}).has_value());
    // Fits in 64 bits, but not once it's turned into microseconds.
    CHECK_FALSE(parse({"seek", "18446744073710"}).has_value());
    CHECK_FALSE(parse({"seek", "+18446744073710"}).has_value());
    CHECK_FALSE(parse({"seek", "99999999:00:00"}).has_value());
    CHECK(parse({"seek", "8640000"})->seek_seconds == 8'640'000); // 100 days, the most
    CHECK_FALSE(parse({"seek", "8640001"}).has_value());
    CHECK_FALSE(parse({"seek", "10", "20"}).has_value());
}

TEST_CASE("queue takes test sources and songs, several ids after one song", "[amctl][queue]") {
    using am::common::TrackSource;
    const auto replaced = parse({"queue", "song", "1440833098", "1440833099", "tone", "song", "7"});
    REQUIRE(replaced.has_value());
    CHECK(replaced->command == Command::ReplaceQueue);
    REQUIRE(replaced->queue_items.size() == 4);
    CHECK(replaced->queue_items[0].source == TrackSource::Catalog);
    CHECK(replaced->queue_items[0].catalog_id == 1440833098);
    CHECK(replaced->queue_items[1].catalog_id == 1440833099);
    CHECK(replaced->queue_items[2].source == TrackSource::Tone);
    CHECK(replaced->queue_items[2].catalog_id == 0);
    CHECK(replaced->queue_items[3].catalog_id == 7);

    const auto added = parse({"--name", "x", "queue", "add", "clear-film", "widevine-film"});
    REQUIRE(added.has_value());
    CHECK(added->command == Command::AppendToQueue);
    REQUIRE(added->queue_items.size() == 2);
    CHECK(added->queue_items[0].source == TrackSource::ClearFilm);
    CHECK(added->queue_items[1].source == TrackSource::WidevineFilm);

    CHECK(parse({"queue"})->queue_items.empty());
}

TEST_CASE("queue's edits take items, or places counted from 1 (#466)", "[amctl][queue]") {
    const auto next = parse({"queue", "next", "song", "7", "8"});
    REQUIRE(next.has_value());
    CHECK(next->command == Command::QueueNext);
    REQUIRE(next->queue_items.size() == 2);
    CHECK(next->queue_items[1].catalog_id == 8);

    const auto play = parse({"queue", "play", "1"});
    REQUIRE(play.has_value());
    CHECK(play->command == Command::QueuePlay);
    CHECK(play->queue_index == 0);
    const auto removed = parse({"queue", "remove", "4095"});
    REQUIRE(removed.has_value());
    CHECK(removed->command == Command::QueueRemove);
    CHECK(removed->queue_index == 4094);
    const auto moved = parse({"queue", "move", "5", "2"});
    REQUIRE(moved.has_value());
    CHECK(moved->command == Command::QueueMove);
    CHECK(moved->queue_index == 4);
    CHECK(moved->move_to == 1);

    CHECK_FALSE(parse({"queue", "next"}).has_value());
    for (const std::string_view place : {"", "0", "-1", "4096", "2x", "99999999999"}) {
        CHECK_FALSE(parse({"queue", "play", place}).has_value());
        CHECK_FALSE(parse({"queue", "remove", place}).has_value());
        CHECK_FALSE(parse({"queue", "move", "1", place}).has_value());
        CHECK_FALSE(parse({"queue", "move", place, "1"}).has_value());
    }
    CHECK_FALSE(parse({"queue", "remove"}).has_value());
    CHECK_FALSE(parse({"queue", "remove", "1", "2"}).has_value());
    CHECK(parse({"queue", "clear"})->command == Command::QueueClear);
    CHECK(parse({"quit"})->command == Command::Quit);
    CHECK_FALSE(parse({"queue", "clear", "1"}).has_value());
    CHECK_FALSE(parse({"queue", "move", "1"}).has_value());
    CHECK_FALSE(parse({"queue", "move", "1", "2", "3"}).has_value());
}

TEST_CASE("shuffle takes on or off (#468)", "[amctl]") {
    CHECK(parse({"shuffle", "on"})->command == Command::Shuffle);
    CHECK(parse({"shuffle", "on"})->shuffle);
    CHECK_FALSE(parse({"shuffle", "off"})->shuffle);
    CHECK_FALSE(parse({"shuffle"}).has_value());
    CHECK_FALSE(parse({"shuffle", "yes"}).has_value());
    CHECK_FALSE(parse({"shuffle", "on", "off"}).has_value());
}

TEST_CASE("station takes a station's id (#484)", "[amctl]") {
    CHECK(parse({"station", "ra.1441164595"})->command == Command::Station);
    CHECK(parse({"station", "ra.1441164595"})->station_id == "ra.1441164595");
    CHECK_FALSE(parse({"station"}).has_value());
    CHECK_FALSE(parse({"station", "1441164595"}).has_value());
    CHECK_FALSE(parse({"station", "ra.1\")"}).has_value());
    CHECK_FALSE(parse({"station", "ra.1", "ra.2"}).has_value());
}

TEST_CASE("autoplay takes on or off (#469)", "[amctl]") {
    CHECK(parse({"autoplay", "on"})->command == Command::Autoplay);
    CHECK(parse({"autoplay", "on"})->autoplay);
    CHECK_FALSE(parse({"autoplay", "off"})->autoplay);
    CHECK_FALSE(parse({"autoplay"}).has_value());
    CHECK_FALSE(parse({"autoplay", "yes"}).has_value());
    CHECK_FALSE(parse({"autoplay", "on", "off"}).has_value());
}

TEST_CASE("equalizer shows, turns on or off, or takes ten gains (#422)", "[amctl]") {
    const auto show = parse({"equalizer"});
    REQUIRE(show);
    CHECK(show->command == Command::Equalizer);
    CHECK_FALSE(show->equalizer_on);

    const auto off = parse({"equalizer", "off"});
    REQUIRE(off);
    CHECK(off->equalizer_on == false);
    CHECK_FALSE(off->equalizer_gains); // it keeps the ones it has

    const auto set =
        parse({"equalizer", "+6", "3.5", "0", "-0.4", "-12", "12", "1", "2", "3", "-3.25"});
    REQUIRE(set);
    CHECK(set->equalizer_on == true);
    REQUIRE(set->equalizer_gains);
    const std::array<std::int16_t, 10> tenths{60, 35, 0, -4, -120, 120, 10, 20, 30, -33};
    CHECK(*set->equalizer_gains == tenths);

    CHECK_FALSE(parse({"equalizer", "loud"}));
    CHECK_FALSE(parse({"equalizer", "on", "off"}));
    CHECK_FALSE(parse({"equalizer", "1", "2", "3", "4", "5", "6", "7", "8", "9"}));
    CHECK_FALSE(parse({"equalizer", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11"}));
    for (const std::string_view bad : {"12.1", "-13", "nan", "inf", "1dB", "", "+", "+-6", "1e9"}) {
        INFO(bad);
        CHECK_FALSE(parse({"equalizer", "0", "0", "0", "0", "0", "0", "0", "0", "0", bad}));
    }
}

TEST_CASE("queue refuses what isn't an item", "[amctl][queue]") {
    CHECK_FALSE(parse({"queue", "add"}).has_value());       // nothing to add
    CHECK_FALSE(parse({"queue", "song"}).has_value());      // no id
    CHECK_FALSE(parse({"queue", "song", "0"}).has_value()); // not a catalog id
    CHECK_FALSE(parse({"queue", "song", "12x"}).has_value());
    CHECK_FALSE(parse({"queue", "1440833098"}).has_value()); // an id needs `song` before it
    CHECK_FALSE(parse({"queue", "tone", "film"}).has_value());
    CHECK_FALSE(parse({"queue", "add", "add", "tone"}).has_value());
    CHECK_FALSE(parse({"next", "tone"}).has_value());
    CHECK_FALSE(parse({"previous", "2"}).has_value());

    const auto bad = parse({"queue", "tone", "Tone"});
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().find("\"Tone\"") != std::string::npos);
}

TEST_CASE("queue takes at most as many items as the daemon keeps", "[amctl][queue]") {
    std::vector<std::string_view> words{"queue"};
    for (std::size_t i = 0; i < am::common::kMaxQueueItems; ++i) {
        words.emplace_back("tone");
    }
    CHECK(parse_arguments(words).has_value());
    words.emplace_back("tone");
    CHECK_FALSE(parse_arguments(words).has_value());
}

TEST_CASE("repeat takes off, all or one (#318)", "[amctl]") {
    using am::common::RepeatMode;
    const auto all = parse({"repeat", "all"});
    REQUIRE(all.has_value());
    CHECK(all->command == Command::Repeat);
    CHECK(all->repeat_mode == RepeatMode::All);
    CHECK(parse({"repeat", "off"})->repeat_mode == RepeatMode::Off);
    CHECK(parse({"repeat", "one"})->repeat_mode == RepeatMode::One);
    CHECK(am::amctl::repeat_name(RepeatMode::One) == "one");

    CHECK_FALSE(parse({"repeat"}).has_value());
    CHECK_FALSE(parse({"repeat", "All"}).has_value());
    CHECK_FALSE(parse({"repeat", "song"}).has_value());
    CHECK_FALSE(parse({"repeat", ""}).has_value());
    CHECK_FALSE(parse({"repeat", "all", "one"}).has_value());
}

TEST_CASE("auth asks where sign-in stands, or signs in or out", "[amctl]") {
    using am::common::AuthAction;
    const auto query = parse({"auth"});
    REQUIRE(query.has_value());
    CHECK(query->command == Command::Auth);
    CHECK(query->auth_action == AuthAction::Query);
    CHECK(parse({"auth", "sign-in"})->auth_action == AuthAction::SignIn);
    CHECK(parse({"auth", "sign-out"})->auth_action == AuthAction::SignOut);

    CHECK_FALSE(parse({"auth", "login"}).has_value());
    CHECK_FALSE(parse({"auth", "Sign-in"}).has_value());
    CHECK_FALSE(parse({"auth", ""}).has_value());
    CHECK_FALSE(parse({"auth", "sign-out", "now"}).has_value());
}

TEST_CASE("a refused sign-in or sign-out says the one reason for it (#189)", "[amctl]") {
    using am::amctl::auth_refusal_text;
    using am::common::AuthAction;
    using am::common::AuthProblem;
    using am::common::AuthState;
    using am::common::AuthStatusBody;
    using am::common::CommandStatus;
    const auto refused = [](AuthAction action, AuthState state,
                            AuthProblem problem = AuthProblem::None) {
        return auth_refusal_text(
            action, CommandStatus::Failed,
            AuthStatusBody{.state = state, .problem = problem, .reserved = {}});
    };
    for (const AuthAction action : {AuthAction::SignIn, AuthAction::SignOut}) {
        CHECK(refused(action, AuthState::Checking) == "the daemon is still reading the keyring");
        CHECK(refused(action, AuthState::Unavailable).starts_with("there's no keyring"));
        CHECK(refused(action, AuthState::Unavailable, AuthProblem::VaultRefused)
                  .starts_with("the keyring wouldn't hand over the sign-in"));
    }
    CHECK(refused(AuthAction::SignIn, AuthState::SignedOut)
              .starts_with("the daemon couldn't start the browser"));
    CHECK(refused(AuthAction::SignOut, AuthState::SignedIn) == "the daemon tried and failed");

    // The other answers don't depend on where sign-in stands.
    const AuthStatusBody checking{.state = AuthState::Checking, .problem = {}, .reserved = {}};
    CHECK(auth_refusal_text(AuthAction::SignIn, CommandStatus::NotSupported, checking) ==
          "this daemon was built without CEF, so it can't serve the sign-in page");
    CHECK(auth_refusal_text(AuthAction::SignOut, CommandStatus::BadRequest, checking) ==
          "the daemon didn't understand the request");
}

TEST_CASE("amctl words every sign-in state", "[amctl]") {
    using am::amctl::auth_state_text;
    using am::common::AuthProblem;
    using am::common::AuthState;
    CHECK(auth_state_text(AuthState::SignedOut, AuthProblem::None).starts_with("signed out"));
    CHECK(auth_state_text(AuthState::SigningIn, AuthProblem::None) == "signing in");
    CHECK(auth_state_text(AuthState::SignedIn, AuthProblem::None).starts_with("signed in"));
}

TEST_CASE("every playback problem has its own words", "[amctl]") {
    using am::amctl::problem_name;
    using am::common::PlaybackProblem;
    std::set<std::string_view> names;
    for (std::uint8_t value = 0; value <= static_cast<std::uint8_t>(PlaybackProblem::SignInRefused);
         ++value) {
        names.insert(problem_name(PlaybackProblem{value}));
    }
    CHECK(names.size() == 11);
    CHECK(problem_name(PlaybackProblem{200}) == problem_name(PlaybackProblem::SongFailed));
}
