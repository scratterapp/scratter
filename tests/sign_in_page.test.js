// node sign_in_page.test.js <dump_sign_in_page>. Runs the sign-in page's scripts with a fake
// MusicKit and fetch() (#297).

'use strict';

const assert = require('node:assert/strict');
const { execFileSync } = require('node:child_process');
const test = require('node:test');
const vm = require('node:vm');

const html = execFileSync(process.argv[2], { encoding: 'utf8' });
assert.equal(html.includes('<script>'), false, 'no inline script without a nonce');
const inline = [...html.matchAll(/<script nonce="([^"]+)">([\s\S]*?)<\/script>/g)];
assert.equal(inline.length, 2, 'the page has two inline scripts with nonces');
assert.equal(inline[0][1], inline[1][1], 'both inline scripts carry the same nonce');
assert.ok(inline[0].index < html.indexOf('musickit.js'), 'the stand-in comes before MusicKit JS');
assert.ok(inline[1].index > html.indexOf('musickit.js'), 'the page\'s script comes after it');
const storageScript = new vm.Script(inline[0][2], { filename: 'sign_in_server.hpp (storage)' });
const pageScript = new vm.Script(inline[1][2], { filename: 'sign_in_server.hpp (page)' });

const kUserToken = 'user-token';

async function settle() {
    for (let i = 0; i < 5; ++i) await new Promise((done) => setImmediate(done));
}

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

function storageWindow() {
    const { context, written } = browserWindow();
    vm.createContext(context);
    storageScript.runInContext(context);
    return { page: context, written };
}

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
    assert.equal(storage.getItem('a'), '1');
    assert.equal(storage.length, 2);
    assert.deepEqual([storage.key(0), storage.key(1), storage.key(2)], ['a', 'b', null]);
    storage.setItem('a', 'one');
    assert.equal(storage.length, 2);
    storage.removeItem('a');
    assert.equal(storage.getItem('a'), null);
    assert.equal(storage.length, 1);
    storage.clear();
    assert.equal(storage.length, 0);
    page.sessionStorage.setItem('s', 'x');
    assert.equal(page.localStorage.getItem('s'), null);
});

test('the stand-ins can\'t be swapped back for the browser\'s storage', () => {
    const { page } = storageWindow();
    const memory = page.localStorage;
    assert.throws(() => Object.defineProperty(page, 'localStorage', { value: {} }));
    assert.throws(() => { page.localStorage = {}; });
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
