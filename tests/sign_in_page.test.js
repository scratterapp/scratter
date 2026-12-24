// Runs the browser sign-in page's scripts (sign_in_page_html(),
// src/daemon/cef_host/sign_in_server.hpp) under Node with a fake MusicKit and
// fetch(). test_sign_in_server.cpp checks the page's text and the server's
// answers; this checks what the page does with them (#297). Nothing here
// reaches Apple or the daemon.
//
//   node sign_in_page.test.js <dump_sign_in_page>

'use strict';

const assert = require('node:assert/strict');
const { execFileSync } = require('node:child_process');
const test = require('node:test');
const vm = require('node:vm');

const html = execFileSync(process.argv[2], { encoding: 'utf8' });
const inline = [...html.matchAll(/<script>([\s\S]*?)<\/script>/g)];
// The storage stand-in, before MusicKit JS, then the page's own script.
assert.equal(inline.length, 2, 'the page has two inline scripts');
assert.ok(inline[0].index < html.indexOf('musickit.js'), 'the stand-in comes before MusicKit JS');
assert.ok(inline[1].index > html.indexOf('musickit.js'), 'the page\'s script comes after it');
const storageScript = new vm.Script(inline[0][1], { filename: 'sign_in_server.hpp (storage)' });
const pageScript = new vm.Script(inline[1][1], { filename: 'sign_in_server.hpp (page)' });

const kUserToken = 'user-token';

// Lets every promise the page is waiting on run as far as it can.
async function settle() {
    for (let i = 0; i < 5; ++i) await new Promise((done) => setImmediate(done));
}

// A window whose storage is the browser's: anything written there would
// reach the profile on disk, so it's recorded in `written`.
function browserWindow() {
    const written = [];
    const browserStorage = (name) => ({
        setItem: (key, value) => written.push(`${name} ${key}=${value}`),
        getItem: () => null,
        clear: () => {},
    });
    const context = {};
    context.window = context;
    Object.defineProperty(context, 'localStorage',
                          { value: browserStorage('local'), configurable: true });
    Object.defineProperty(context, 'sessionStorage',
                          { value: browserStorage('session'), configurable: true });
    return { context, written };
}

// The stand-in on its own.
function storageWindow() {
    const { context, written } = browserWindow();
    vm.createContext(context);
    storageScript.runInContext(context);
    return { page: context, written };
}

// The whole page, as a browser runs it. MusicKit's authorize() stores the
// token in the page's storage, as the real one does, and answers with
// `authorize`'s result; fetch() answers with `sent`, or fails without one.
function openPage({ configures = true, authorize = () => kUserToken, sent = { ok: true } } = {}) {
    const { context, written } = browserWindow();
    const elements = {
        go: { textContent: '', disabled: true, hidden: false, onclick: null },
        note: { textContent: '' },
    };
    const posts = [];
    const replaced = [];
    context.document = { getElementById: (id) => elements[id] };
    context.MusicKit = {
        configure: async () => {
            if (!configures) throw new Error('unreachable');
            return {
                authorize: async () => {
                    const token = authorize();
                    context.localStorage.setItem('music.abc.u', token);
                    context.sessionStorage.setItem('music.abc.s', token);
                    return token;
                },
            };
        },
    };
    context.fetch = async (url, options) => {
        posts.push({ url, method: options.method, body: options.body });
        if (!sent) throw new TypeError('Failed to fetch');
        return sent;
    };
    context.location = { replace: (url) => replaced.push(url) };
    vm.createContext(context);
    storageScript.runInContext(context);
    pageScript.runInContext(context);
    return { page: context, written, go: elements.go, note: elements.note, posts, replaced };
}

test('what the page stores stays in memory, never in the browser\'s storage', () => {
    const { page, written } = storageWindow();
    for (const storage of [page.localStorage, page.sessionStorage]) {
        storage.setItem('music.abc.u', kUserToken);
        assert.equal(storage.getItem('music.abc.u'), kUserToken);
    }
    assert.equal(page.window.localStorage, page.localStorage);
    assert.deepEqual(written, []);
});

test('the stand-ins do what Storage does', () => {
    const { page } = storageWindow();
    const storage = page.localStorage;
    assert.equal(storage.length, 0);
    assert.equal(storage.getItem('missing'), null);
    assert.equal(storage.key(0), null);
    storage.setItem('a', 1);
    storage.setItem('b', 'two');
    assert.equal(storage.getItem('a'), '1'); // values become strings, as in Storage
    assert.equal(storage.length, 2);
    assert.deepEqual([storage.key(0), storage.key(1), storage.key(2)], ['a', 'b', null]);
    storage.setItem('a', 'one');
    assert.equal(storage.length, 2);
    storage.removeItem('a');
    assert.equal(storage.getItem('a'), null);
    assert.equal(storage.length, 1);
    storage.clear();
    assert.equal(storage.length, 0);
    // Separate stores, like the real two.
    page.sessionStorage.setItem('s', 'x');
    assert.equal(page.localStorage.getItem('s'), null);
});

test('the stand-ins can\'t be swapped back for the browser\'s storage', () => {
    const { page } = storageWindow();
    const memory = page.localStorage;
    assert.throws(() => Object.defineProperty(page, 'localStorage', { value: {} }));
    assert.throws(() => { page.localStorage = {}; }); // read-only (this file is strict)
    assert.equal(page.localStorage, memory);
});

test('a sign-in posts the token and leaves for /done in the page\'s place', async () => {
    const p = openPage();
    await settle();
    assert.equal(p.go.disabled, false);
    await p.go.onclick();
    await settle();
    assert.deepEqual(p.posts, [{ url: '/token', method: 'POST', body: kUserToken }]);
    assert.deepEqual(p.replaced, ['/done']);
    assert.deepEqual(p.written, []);
    assert.equal(p.page.localStorage.length, 0);
    assert.equal(p.page.sessionStorage.length, 0);
});

test('a token the daemon refuses stays on the page, to try again', async () => {
    const p = openPage({ sent: { ok: false, status: 400 } });
    await settle();
    await p.go.onclick();
    await settle();
    assert.equal(p.posts.length, 1);
    assert.deepEqual(p.replaced, []);
    assert.equal(p.go.textContent, 'Try again');
    assert.equal(p.go.disabled, false);
    assert.match(p.note.textContent, /didn't finish/);
    assert.deepEqual(p.written, []);
    assert.equal(p.page.localStorage.length, 0);
    assert.equal(p.page.sessionStorage.length, 0);
});

// After the daemon's ten minutes the server answers 404 for a moment, then is
// gone, so trying again can't work (#301). With no answer at all the page
// can't tell whether the token arrived, and doesn't pretend to (#512).
for (const [what, sent, says] of [
    ['has ended', { ok: false, status: 404 }, /has ended\. Start it again from the app/],
    ['doesn\'t answer', null, /didn't answer\. Check there whether you're signed in/],
]) {
    test(`once the sign-in ${what}, the page says to go back to the app`, async () => {
        const p = openPage({ sent });
        await settle();
        await p.go.onclick();
        await settle();
        assert.equal(p.posts.length, 1);
        assert.deepEqual(p.replaced, []);
        assert.equal(p.go.hidden, true);
        assert.match(p.note.textContent, says);
        assert.deepEqual(p.written, []);
        assert.equal(p.page.localStorage.length, 0);
        assert.equal(p.page.sessionStorage.length, 0);
    });
}

test('a sign-in Apple doesn\'t finish posts nothing and stays on the page', async () => {
    const p = openPage({ authorize: () => { throw new Error('closed'); } });
    await settle();
    await p.go.onclick();
    await settle();
    assert.deepEqual(p.posts, []);
    assert.deepEqual(p.replaced, []);
    assert.equal(p.go.textContent, 'Try again');
    assert.equal(p.go.disabled, false);
});

test('MusicKit that won\'t configure hides the button', async () => {
    const p = openPage({ configures: false });
    await settle();
    assert.equal(p.go.hidden, true);
    assert.match(p.note.textContent, /couldn't be reached/);
    assert.deepEqual(p.replaced, []);
});
