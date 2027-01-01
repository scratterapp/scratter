#!/bin/bash
# Builds the Arch package from the last commit and tries it, in Docker containers it throws away:
#
#     packaging/linux/check-package.sh
#
# The first container has only what the PKGBUILD asks for while it builds the package and checks
# what's in it. Then it runs the tests of the Qt player against the same build. The second is a
# plain Arch that installs the package, opens the window with no account, and removes it again.
# A package that passes is left in build/.
#
# Nothing is played, and there's no Widevine: that needs a person with an Apple ID.
set -euo pipefail

browser_tests=(test_web_view test_qt_web_view test_web_view_host test_web_view_page
               test_daemon test_daemon_link test_sign_in_journeys)

# SDL opens these while running, so nothing else notices when one is missing.
window_libraries=(libEGL.so.1 libGL.so.1 libX11.so.6 libXcursor.so.1 libXext.so.6 libXfixes.so.3
                  libXi.so.6 libXrandr.so.2 libwayland-client.so.0 libwayland-cursor.so.0
                  libwayland-egl.so.1 libxkbcommon.so.0)

step() { echo; echo "==> $*"; }
fail() { echo "FAIL: $*" >&2; exit 1; }

in_build_container() {
    step "Install what the PKGBUILD asks for"
    useradd --create-home builder
    install -d -o builder /home/builder/package
    cd /home/builder/package
    cp /out/PKGBUILD .
    local wanted
    mapfile -t wanted < <(runuser -u builder -- makepkg --printsrcinfo |
                          sed -nE 's/^\t(make)?depends = //p')
    pacman -Syu --noconfirm --noprogressbar --needed "${wanted[@]}"
    # Chromium's sandbox needs this. Without it the Qt tests would skip.
    runuser -u builder -- unshare --user --map-root-user true ||
        fail "a normal user can't make user namespaces here"

    step "Build the package"
    git config --system --add safe.directory '*'
    runuser -u builder -- makepkg
    local package
    package=$(runuser -u builder -- makepkg --packagelist | grep -v -- -debug-)
    cp "$package" /out/

    step "Check what's in it"
    bsdtar -tf "$package" | grep -v '/$' | tee /tmp/files
    # A list of what may be there, so that a browser, Widevine, a token or a test can't slip in.
    if grep -vxE \
        -e '\.(BUILDINFO|MTREE|PKGINFO)' \
        -e 'usr/bin/(am-ui|amctl|scratterd)' \
        -e 'usr/share/applications/scratter\.desktop' \
        -e 'usr/share/icons/hicolor/([0-9]+)x\1/apps/scratter\.png' \
        -e 'usr/share/licenses/scratter/(LEGAL\.md|LICENSE|THIRD_PARTY_NOTICES\.txt)' \
        /tmp/files; then
        fail "the package has the files above, which don't belong in it"
    fi
    if grep -rqE 'eyJ[A-Za-z0-9_-]{10,}\.eyJ|BEGIN [A-Z ]*PRIVATE KEY' pkg/scratter/usr; then
        fail "there's a token or a private key in the package"
    fi

    step "Check binary hardening"
    local program binary
    for program in scratterd am-ui amctl; do
        binary=pkg/scratter/usr/bin/$program
        # Not grep -q: it leaves at the first match, and a tool with more to say then fails.
        readelf -hW "$binary" | grep 'Position-Independent Executable' > /dev/null ||
            fail "$program is not PIE"
        readelf -lW "$binary" | grep GNU_RELRO > /dev/null || fail "$program lacks GNU_RELRO"
        readelf -dW "$binary" | grep BIND_NOW > /dev/null || fail "$program lacks BIND_NOW"
        readelf -lW "$binary" | grep -E 'GNU_STACK.*RW ' > /dev/null ||
            fail "$program has executable stack"
        nm -D "$binary" | grep __stack_chk_fail > /dev/null ||
            fail "$program lacks the stack protector"
        nm -D "$binary" | grep '_chk@' > /dev/null || fail "$program lacks _FORTIFY_SOURCE"
    done

    step "Check its dependencies"
    pacman -S --noconfirm --noprogressbar --needed namcap desktop-file-utils
    # The PKGBUILD as people get it, not the copy here with another source.
    namcap src/scratter/packaging/linux/PKGBUILD "$package" | tee /tmp/namcap
    # The licenses it misses are in THIRD_PARTY_NOTICES.txt.
    if grep ' E: ' /tmp/namcap | grep -v 'Uncommon license identifiers'; then
        fail "namcap found the errors above"
    fi
    desktop-file-validate "pkg/scratter/usr/share/applications/scratter.desktop"

    step "Test the Qt player"
    # The sign-in tests need these. CMake didn't find them before, so it has to look again.
    pacman -S --noconfirm --noprogressbar --needed chromium nodejs
    runuser -u builder -- cmake src/build
    runuser -u builder -- cmake --build src/build --target "${browser_tests[@]}"
    # ctest runs each case in a process of its own, which the browser's switches need. It also
    # lists the tests of programs that weren't built, so it gets the names of these.
    local test
    for test in "${browser_tests[@]}"; do
        runuser -u builder -- "src/build/tests/$test" --list-tests --verbosity quiet
    done > /tmp/tests
    # These are only in tests/CMakeLists.txt.
    printf '%s\n' am-ui_loads_no_qt amctl_loads_no_qt qt_web_view_ignores_environment >> /tmp/tests
    runuser -u builder -- src/build/tests/test_sign_in_journeys --list-tests --verbosity quiet \
        > /tmp/sign-in-tests
    runuser -u builder -- env LANG=C.UTF-8 XDG_RUNTIME_DIR="$(runuser -u builder -- mktemp -d)" \
        dbus-run-session -- ctest --test-dir src/build --tests-from-file /tmp/tests \
        -j "$(nproc)" --timeout 120 --output-on-failure --output-log /tmp/ctest.log
    # ctest passes a test that skips, and no sign-in test may.
    if grep -F -f /tmp/sign-in-tests /tmp/ctest.log | grep Skipped; then
        fail "the sign-in tests above didn't run"
    fi
}

in_plain_container() {
    step "Install the package"
    pacman -Syu --noconfirm --noprogressbar
    pacman -U --noconfirm --noprogressbar /out/*.pkg.tar.zst
    pacman -Qlq scratter | grep -v '/$' > /tmp/files
    local program library
    for program in scratterd am-ui amctl; do
        if ldd "/usr/bin/$program" | grep 'not found'; then fail "$program misses a library"; fi
    done
    ldconfig -p > /tmp/libraries
    for library in "${window_libraries[@]}"; do
        grep -qF "$library " /tmp/libraries || fail "the window needs $library, and no dependency has it"
    done

    step "Open the window from the launcher"
    pacman -S --noconfirm --noprogressbar --needed xorg-server-xvfb
    useradd --create-home listener
    runuser -u listener -- env HOME=/home/listener bash "$0" --as-listener

    step "Remove the package"
    pacman -R --noconfirm --noprogressbar scratter
    local file
    while IFS= read -r file; do
        if [ -e "$file" ] || [ -L "$file" ]; then fail "removing the package left $file"; fi
    done < /tmp/files
}

as_listener() {
    XDG_RUNTIME_DIR=$(mktemp -d)
    export XDG_RUNTIME_DIR LANG=C.UTF-8 DISPLAY=:7 SDL_VIDEO_DRIVER=x11
    # A sound card that goes nowhere.
    echo 'pcm.!default { type null }' > ~/.asoundrc
    Xvfb "$DISPLAY" -screen 0 1024x600x24 > /tmp/xvfb.log 2>&1 &
    local screen=$!
    timeout 20 bash -c 'until [ -e /tmp/.X11-unix/X7 ]; do sleep 0.1; done' || fail "Xvfb didn't start"

    "$(sed -n 's/^Exec=//p' /usr/share/applications/scratter.desktop)" &
    local window=$! daemon
    local log=~/.local/state/scratter/scratterd.log
    # The window starts the daemon.
    timeout 20 bash -c 'until amctl ping 2> /dev/null; do sleep 0.2; done' ||
        { cat "$log" 2> /dev/null || true; fail "the window didn't start the daemon"; }
    daemon=$(pgrep -x scratterd)
    timeout 20 bash -c 'until grep -q "web view started" "$0"; do sleep 0.2; done' "$log" ||
        { cat "$log" 2> /dev/null || true; fail "the daemon didn't start QtWebEngine"; }
    amctl status

    kill "$window"
    wait "$window" || fail "the window ended with $?"
    # The daemon goes with its last window.
    timeout 20 tail --pid="$daemon" -f /dev/null || fail "closing the window left the daemon running"
    grep -q "stopped cleanly" "$log" ||
        { cat "$log" 2> /dev/null || true; fail "the daemon didn't stop cleanly"; }
    cat "$log"
    kill "$screen"
}

case "${1:-}" in
    --build) in_build_container ;;
    --install) in_plain_container ;;
    --as-listener) as_listener ;;
    "")
        repo=$(git -C "$(dirname "$0")" rev-parse --show-toplevel)
        out=$(mktemp -d)
        trap 'rm -rf "$out"' EXIT
        chmod 755 "$out"
        # The PKGBUILD fetches a release's tag. Point it at the last commit here instead.
        git clone --quiet --bare "$repo" "$out/source.git"
        git -C "$out/source.git" update-ref refs/heads/package-check HEAD
        git -C "$out/source.git" show HEAD:packaging/linux/PKGBUILD > "$out/PKGBUILD"
        # shellcheck disable=SC2016 # makepkg fills in $pkgname
        echo 'source=("$pkgname::git+file:///out/source.git#branch=package-check")' >> "$out/PKGBUILD"
        cp "$0" "$out/check-package.sh"
        run() {
            # By tag, not by digest: it has to be the Arch that people have today.
            # Docker's usual filter blocks the system calls Chromium's sandbox needs.
            docker run --rm --init --network host --security-opt seccomp=unconfined \
                --volume "$out:/out" "archlinux:$1" bash /out/check-package.sh "$2"
        }
        run base-devel --build
        run base --install
        mkdir -p "$repo/build"
        cp "$out"/*.pkg.tar.zst "$repo/build/"
        step "The package works"
        ;;
    *) fail "unknown option $1" ;;
esac
