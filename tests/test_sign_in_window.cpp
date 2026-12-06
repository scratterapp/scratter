// The Apple ID sign-in's bookkeeping in the hidden browser
// (src/daemon/cef_host/sign_in_window.hpp, #154): when amSignIn() runs, the
// one window it may open, and how the sign-in ends, without CEF or a real
// window. Each test plays the CEF callbacks PageClient forwards, in the
// order CEF calls them.

#include "daemon/cef_host/sign_in_window.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace {

using am::daemon::PageEvent;
using am::daemon::PageEventKind;
using am::daemon::PageSignIn;
using am::daemon::SignInPage;
using am::daemon::SignInSteps;
using am::daemon::SignInWindow;

// What the page's am:sign-in ok line turns into.
PageEvent signed_in(std::string token) {
    PageEvent event;
    event.kind = PageEventKind::SignIn;
    event.sign_in = PageSignIn::SignedIn;
    event.user_token = std::move(token);
    return event;
}

PageEvent cancelled() {
    PageEvent event;
    event.kind = PageEventKind::SignIn;
    event.sign_in = PageSignIn::Cancelled;
    return event;
}

bool does_nothing(const SignInSteps& steps) {
    return !steps.run_sign_in && !steps.cancel_in_page && !steps.close_window && !steps.ended;
}

// Whether `steps` end the sign-in with a failure the host made up, saying `why`.
bool fails(const SignInSteps& steps, std::string_view why) {
    return steps.ended && steps.ended->kind == PageEventKind::SignIn &&
           steps.ended->sign_in == PageSignIn::Failed && steps.ended->text == why &&
           steps.ended->user_token.empty();
}

// A sign-in on the loaded player page, its window allowed and being created.
// The number names the window in window_created() and window_closed().
std::uint32_t opening(SignInWindow& sign_in) {
    REQUIRE(sign_in.start(SignInPage::Player, true).run_sign_in);
    const auto attempt = sign_in.open_window();
    REQUIRE(attempt);
    return *attempt;
}

} // namespace

TEST_CASE("A sign-in on the loaded player page runs amSignIn() at once") {
    SignInWindow sign_in;
    const SignInSteps steps = sign_in.start(SignInPage::Player, true);
    CHECK(steps.run_sign_in);
    CHECK_FALSE(steps.cancel_in_page);
    CHECK_FALSE(steps.ended);
    CHECK(sign_in.active());
    // Its window, once.
    CHECK(sign_in.open_window());
    CHECK_FALSE(sign_in.open_window());
}

TEST_CASE("A sign-in waits for the player page to load") {
    SignInWindow sign_in;
    CHECK(does_nothing(sign_in.start(SignInPage::Player, false)));
    CHECK(sign_in.active());
    CHECK_FALSE(sign_in.open_window()); // amSignIn() hasn't run yet
    CHECK(sign_in.page_loaded().run_sign_in);
    CHECK(sign_in.open_window());
    // A later load of the page doesn't sign in again.
    CHECK(does_nothing(sign_in.page_loaded()));
}

TEST_CASE("Nothing runs amSignIn() without a sign-in") {
    SignInWindow sign_in;
    CHECK(does_nothing(sign_in.page_loaded()));
    CHECK_FALSE(sign_in.open_window());
    CHECK_FALSE(sign_in.active());
}

TEST_CASE("A sign-in on another page fails at once") {
    SignInWindow sign_in;
    const SignInSteps steps = sign_in.start(SignInPage::Other, true);
    CHECK(fails(steps, "the player page isn't open"));
    CHECK_FALSE(steps.run_sign_in);
    CHECK_FALSE(sign_in.active());
    CHECK(does_nothing(sign_in.page_loaded()));
}

TEST_CASE("A sign-in asked for before CEF is up waits for the page") {
    SignInWindow sign_in;
    CHECK(does_nothing(sign_in.start(SignInPage::NotOpenYet, false)));
    CHECK(sign_in.active());

    SECTION("which opens on the player page") {
        CHECK(sign_in.page_loaded().run_sign_in);
        CHECK(sign_in.open_window());
    }
    SECTION("which opens on a film instead") {
        const SignInSteps steps = sign_in.give_up("the player page isn't open");
        CHECK(fails(steps, "the player page isn't open"));
        CHECK_FALSE(sign_in.active());
        CHECK(does_nothing(sign_in.page_loaded()));
    }
}

TEST_CASE("The page answers how the sign-in ended") {
    SignInWindow sign_in;
    const std::uint32_t attempt = opening(sign_in);
    CHECK(does_nothing(sign_in.window_created(attempt)));

    PageEvent answer = signed_in("the-token");
    SignInSteps steps = sign_in.answered(answer);
    REQUIRE(steps.ended);
    CHECK(steps.ended->sign_in == PageSignIn::SignedIn);
    CHECK(steps.ended->user_token == "the-token");
    // Apple's page waits for its opener to close it.
    CHECK(steps.close_window == attempt);
    CHECK_FALSE(sign_in.active());
    CHECK_FALSE(sign_in.open_window());

    // A second answer is dropped, and its token wiped.
    PageEvent again = signed_in("another-token");
    CHECK(does_nothing(sign_in.answered(again)));
    CHECK(again.user_token.empty());
}

TEST_CASE("A cancel closes the sign-in window and drops the page's answer") {
    SignInWindow sign_in;
    const std::uint32_t attempt = opening(sign_in);
    CHECK(does_nothing(sign_in.window_created(attempt)));

    const SignInSteps steps = sign_in.cancel();
    CHECK(steps.close_window == attempt);
    CHECK(steps.cancel_in_page);
    CHECK_FALSE(steps.ended); // the daemon has moved on
    CHECK_FALSE(sign_in.active());

    // MusicKit notices the window went and answers; nobody's listening.
    PageEvent late = signed_in("late-token");
    CHECK(does_nothing(sign_in.answered(late)));
    CHECK(late.user_token.empty());
    PageEvent late_cancel = cancelled();
    CHECK(does_nothing(sign_in.answered(late_cancel)));
}

TEST_CASE("A cancel while the sign-in window is opening closes it once it exists") {
    SignInWindow sign_in;
    const std::uint32_t attempt = opening(sign_in);
    CHECK_FALSE(sign_in.cancel().ended);
    const SignInSteps created = sign_in.window_created(attempt);
    CHECK(created.close_window == attempt);
    CHECK_FALSE(created.ended);
    CHECK(sign_in.window_closed(attempt));
    PageEvent late = cancelled();
    CHECK(does_nothing(sign_in.answered(late)));
}

TEST_CASE("A cancel before amSignIn() has run keeps it from running") {
    SignInWindow sign_in;
    CHECK(does_nothing(sign_in.start(SignInPage::Player, false)));
    const SignInSteps steps = sign_in.cancel();
    CHECK(steps.cancel_in_page); // forgets an amSignIn() waiting for amConfigure
    CHECK_FALSE(steps.ended);
    CHECK(does_nothing(sign_in.page_loaded()));
    CHECK_FALSE(sign_in.open_window());
}

TEST_CASE("A sign-in can start again after one ends") {
    SignInWindow sign_in;
    const std::uint32_t attempt = opening(sign_in);
    CHECK(does_nothing(sign_in.window_created(attempt)));
    PageEvent answer = cancelled();
    CHECK(sign_in.answered(answer).ended);
    CHECK(sign_in.window_closed(attempt));

    CHECK(sign_in.start(SignInPage::Player, true).run_sign_in);
    CHECK(sign_in.open_window());
}

TEST_CASE("The page leaving mid-sign-in ends it as failed") {
    SignInWindow sign_in;
    const std::uint32_t attempt = opening(sign_in);
    CHECK(does_nothing(sign_in.window_created(attempt)));

    // The page goes to a film, or its renderer dies: MusicKit can't hand the
    // token to the page that comes next.
    const SignInSteps steps = sign_in.give_up("the player page closed");
    CHECK(fails(steps, "the player page closed"));
    CHECK(steps.close_window == attempt);
    CHECK(steps.cancel_in_page);
    CHECK_FALSE(sign_in.active());

    // Once only, and the page's own answer after it is dropped.
    CHECK(does_nothing(sign_in.give_up("the player page's renderer ended")));
    PageEvent late = signed_in("late-token");
    CHECK(does_nothing(sign_in.answered(late)));
    CHECK(late.user_token.empty());
}

TEST_CASE("The page leaving with no sign-in reports nothing") {
    SignInWindow sign_in;
    CHECK(does_nothing(sign_in.give_up("the player page closed")));
}

TEST_CASE("A sign-in window CEF gives up on can be asked for again") {
    SignInWindow sign_in;
    opening(sign_in);
    CHECK(sign_in.window_aborted());
    CHECK(sign_in.active()); // the page says how it ended
    // The window never opened, so another amSignIn() may open one.
    CHECK(sign_in.start(SignInPage::Player, true).run_sign_in);
    const std::optional<std::uint32_t> again = sign_in.open_window();
    REQUIRE(again);
    // Aborts are only for a window on its way.
    CHECK(does_nothing(sign_in.window_created(*again)));
    CHECK_FALSE(sign_in.window_aborted());
}

TEST_CASE("The player page closing forgets a sign-in window on its way (#155)") {
    SignInWindow sign_in;
    opening(sign_in);
    CHECK_FALSE(sign_in.cancel().ended); // close() cancels first
    sign_in.opener_closed();
    CHECK_FALSE(sign_in.window_aborted()); // already forgotten
}

TEST_CASE("A sign-in window CEF fails to create ends the sign-in (#188)") {
    SignInWindow sign_in;
    const std::uint32_t attempt = opening(sign_in);
    // Neither window_created() nor window_aborted() comes. The deadline does.
    const SignInSteps steps = sign_in.window_overdue(attempt);
    CHECK(fails(steps, "Apple's sign-in window couldn't be opened"));
    CHECK(steps.cancel_in_page);
    CHECK_FALSE(sign_in.active());

    // A window that turns up after all is closed, and nothing more is said.
    const SignInSteps late = sign_in.window_created(attempt);
    CHECK(late.close_window == attempt);
    CHECK_FALSE(late.ended);
    CHECK(sign_in.window_closed(attempt));

    // The next sign-in opens a window of its own.
    CHECK(sign_in.start(SignInPage::Player, true).run_sign_in);
    CHECK(sign_in.open_window());
}

TEST_CASE("A sign-in window that opened in time isn't overdue") {
    SignInWindow sign_in;
    const std::uint32_t attempt = opening(sign_in);
    CHECK(does_nothing(sign_in.window_created(attempt)));
    CHECK(does_nothing(sign_in.window_overdue(attempt)));
    CHECK(sign_in.active());
}

TEST_CASE("An earlier sign-in's deadline doesn't end the next one") {
    SignInWindow sign_in;
    const std::uint32_t first = opening(sign_in);
    CHECK(sign_in.window_aborted());
    PageEvent answer = cancelled();
    CHECK(sign_in.answered(answer).ended);

    const std::uint32_t second = opening(sign_in);
    CHECK(second != first);
    CHECK(does_nothing(sign_in.window_overdue(first)));
    CHECK(sign_in.active());
    CHECK(fails(sign_in.window_overdue(second), "Apple's sign-in window couldn't be opened"));
}

TEST_CASE("A cancelled sign-in's window doesn't count as the next sign-in's") {
    SignInWindow sign_in;
    const std::uint32_t first = opening(sign_in);
    CHECK_FALSE(sign_in.cancel().ended);
    // Signed in again before CEF has said what became of the first window.
    CHECK(sign_in.start(SignInPage::Player, true).run_sign_in);
    CHECK_FALSE(sign_in.open_window()); // one window at a time

    SECTION("the first window's deadline doesn't fail the new sign-in") {
        CHECK(does_nothing(sign_in.window_overdue(first)));
        CHECK(sign_in.active());
        // And the new sign-in may now open a window of its own.
        CHECK(sign_in.open_window());
    }
    SECTION("the first window turning up late is closed") {
        const SignInSteps late = sign_in.window_created(first);
        CHECK(late.close_window == first);
        CHECK_FALSE(late.ended);
        CHECK(sign_in.active());
        CHECK(sign_in.window_closed(first));
        CHECK(sign_in.open_window());
    }
}

TEST_CASE("Ending a sign-in closes its window only if there is one") {
    SignInWindow sign_in;
    CHECK_FALSE(sign_in.start(SignInPage::Player, true).close_window);
    CHECK_FALSE(sign_in.cancel().close_window); // no window was asked for
    CHECK_FALSE(sign_in.start(SignInPage::Other, true).close_window);

    const std::uint32_t attempt = opening(sign_in);
    CHECK_FALSE(sign_in.window_overdue(attempt).close_window); // it never came
}

TEST_CASE("A cancelled sign-in's window that never opens reports nothing") {
    SignInWindow sign_in;
    const std::uint32_t attempt = opening(sign_in);
    CHECK_FALSE(sign_in.cancel().ended);
    CHECK(does_nothing(sign_in.window_overdue(attempt)));
    // And no longer counts as on its way.
    CHECK(sign_in.start(SignInPage::Player, true).run_sign_in);
    CHECK(sign_in.open_window());
}

TEST_CASE("A sign-in window CEF never closes doesn't block the next sign-in (#165)") {
    SignInWindow sign_in;
    const std::uint32_t first = opening(sign_in);
    CHECK(does_nothing(sign_in.window_created(first)));
    PageEvent answer = signed_in("the-token");
    REQUIRE(sign_in.answered(answer).close_window == first);
    // Under Wayland CEF never closed it, and said nothing. Until the deadline
    // it's still there, so the next sign-in can't open a window of its own.
    CHECK(sign_in.start(SignInPage::Player, true).run_sign_in);
    CHECK_FALSE(sign_in.open_window());

    // The deadline forgets it, once.
    CHECK(sign_in.window_close_overdue(first));
    CHECK_FALSE(sign_in.window_close_overdue(first));
    const std::optional<std::uint32_t> second = sign_in.open_window();
    REQUIRE(second);
    CHECK(*second != first);
    CHECK(does_nothing(sign_in.window_created(*second)));

    // The first window going after all leaves the second alone.
    CHECK_FALSE(sign_in.window_closed(first));
    CHECK(sign_in.active());
    CHECK(sign_in.cancel().close_window == *second);
    CHECK(sign_in.window_closed(*second));
}

TEST_CASE("A window cancelled while opening that never closes is forgotten too (#165)") {
    SignInWindow sign_in;
    const std::uint32_t first = opening(sign_in);
    CHECK_FALSE(sign_in.cancel().close_window); // nothing to close yet
    REQUIRE(sign_in.window_created(first).close_window == first);
    // CEF never closes it: it blocks the next sign-in only until the deadline.
    CHECK(sign_in.start(SignInPage::Player, true).run_sign_in);
    CHECK_FALSE(sign_in.open_window());
    CHECK(sign_in.window_close_overdue(first));
    CHECK(sign_in.open_window());
}

TEST_CASE("A window closed twice over is forgotten once") {
    // The page answers, then the daemon quits before the window has closed:
    // both ask to close it, and both deadlines run.
    SignInWindow sign_in;
    const std::uint32_t attempt = opening(sign_in);
    CHECK(does_nothing(sign_in.window_created(attempt)));
    PageEvent answer = cancelled();
    CHECK(sign_in.answered(answer).close_window == attempt);
    CHECK(sign_in.cancel().close_window == attempt);
    CHECK(sign_in.window_close_overdue(attempt));
    CHECK_FALSE(sign_in.window_close_overdue(attempt));
    CHECK_FALSE(sign_in.window_closed(attempt));
}

TEST_CASE("A sign-in window that closes in time isn't overdue") {
    SignInWindow sign_in;
    const std::uint32_t attempt = opening(sign_in);
    CHECK(does_nothing(sign_in.window_created(attempt)));
    CHECK(sign_in.cancel().close_window == attempt);
    CHECK(sign_in.window_closed(attempt));
    CHECK_FALSE(sign_in.window_close_overdue(attempt));
    CHECK_FALSE(sign_in.window_closed(attempt)); // and closes only once
}

TEST_CASE("Only a sign-in window asked to close can be overdue") {
    SignInWindow sign_in;
    const std::uint32_t attempt = opening(sign_in);
    CHECK(does_nothing(sign_in.window_created(attempt)));
    // Still the active sign-in's: the user is signing in.
    CHECK_FALSE(sign_in.window_close_overdue(attempt));
    CHECK(sign_in.cancel().close_window == attempt);
}
