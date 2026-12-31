// node sign_in_browser.js <chromium> <profile dir>. The person's browser and the outside world for
// test_sign_in_journeys.cpp: a headless Chromium over its debugging pipe, a fake MusicKit, and
// a refusal for everything else that isn't on this machine.
//
// Prints the daemon's proxy port, then answers each command line with "ok ..." or "error ...".

'use strict';

const { spawn } = require('node:child_process');
const { once } = require('node:events');
const http = require('node:http');
const readline = require('node:readline');
const { setTimeout: sleep } = require('node:timers/promises');

const [chromium, profile] = process.argv.slice(2);
const kMusicKit = 'https://js-cdn.music.apple.com/musickit/v3/musickit.js';

// Only Apple is faked. authorize() is Apple's window, which the test answers.
const kFakeMusicKit = `window.MusicKit = { configure: async () => ({
  authorize: () => new Promise((resolve, reject) => {
    window.appleAnswers = (token) => {
      if (!token) return reject(new Error('the window was closed'));
      // The real one keeps the token in the browser's storage (#297).
      localStorage.setItem('music.test.media-user-token', token);
      sessionStorage.setItem('music.test.media-user-token', token);
      resolve(token);
    };
  }),
}) };`;

// Everything asked for outside this machine and not answered here, which the test fails on.
const refused = [];

// A proxy that lets nothing through.
async function refusingProxy(asked) {
    const server = http.createServer((request, response) => {
        asked(request.url);
        response.writeHead(403).end();
    });
    server.on('connect', (request, socket) => {
        asked(request.url);
        socket.on('error', () => {});
        socket.end('HTTP/1.1 403 Forbidden\r\n\r\n');
    });
    server.listen(0, '127.0.0.1');
    await once(server, 'listening');
    return server.address().port;
}

async function main() {
    const daemonProxy = await refusingProxy((url) => refused.push(`daemon:${url}`));
    // Chromium's own calls home end here, unrecorded, as they aren't the page's.
    const browserProxy = await refusingProxy(() => {});

    // Chromium sends this machine's own addresses past the proxy, and nothing else. It exits by
    // itself when the pipe closes, so it can't outlive this script.
    const browser = spawn(chromium, [
        '--headless=new', '--remote-debugging-pipe', `--user-data-dir=${profile}`,
        `--proxy-server=127.0.0.1:${browserProxy}`, '--password-store=basic', '--mute-audio',
        '--no-first-run',
    ], { stdio: ['ignore', 'ignore', 'ignore', 'pipe', 'pipe'] });
    const exited = once(browser, 'exit');
    const [, , , toBrowser, fromBrowser] = browser.stdio;

    let lastId = 0;
    const waiting = new Map();
    const send = (method, params = {}, sessionId = undefined) => new Promise((resolve, reject) => {
        const id = ++lastId;
        waiting.set(id, { resolve, reject });
        toBrowser.write(JSON.stringify({ id, method, params, sessionId }) + '\0');
    });
    // Each request of the page stops here first.
    const route = ({ requestId, request }, sessionId) => {
        const { hostname } = new URL(request.url);
        if (request.url === kMusicKit) {
            return send('Fetch.fulfillRequest', {
                requestId,
                responseCode: 200,
                responseHeaders: [{ name: 'Content-Type', value: 'text/javascript' }],
                body: Buffer.from(kFakeMusicKit).toString('base64'),
            }, sessionId);
        }
        if (hostname === '127.0.0.1' || hostname.endsWith('.localhost')) {
            return send('Fetch.continueRequest', { requestId }, sessionId);
        }
        refused.push(`browser:${request.url}`);
        return send('Fetch.failRequest', { requestId, errorReason: 'BlockedByClient' }, sessionId);
    };
    let received = '';
    fromBrowser.setEncoding('utf8');
    fromBrowser.on('data', (data) => {
        const messages = (received + data).split('\0');
        received = messages.pop();
        for (const message of messages.map((text) => JSON.parse(text))) {
            if (message.method === 'Fetch.requestPaused') {
                // Fails for a request the page has dropped in the meantime.
                route(message.params, message.sessionId).catch(() => {});
            } else if (message.error) {
                waiting.get(message.id)?.reject(new Error(message.error.message));
            } else {
                waiting.get(message.id)?.resolve(message.result);
            }
        }
    });
    exited.then(() => waiting.forEach((call) => call.reject(new Error('the browser is gone'))));

    const { targetId } = await send('Target.createTarget', { url: 'about:blank' });
    const { sessionId } = await send('Target.attachToTarget', { targetId, flatten: true });
    await send('Fetch.enable', {}, sessionId);

    const evaluate = async (expression) => {
        const { result, exceptionDetails } = await send(
            'Runtime.evaluate', { expression, returnByValue: true }, sessionId);
        if (exceptionDetails) throw new Error(exceptionDetails.exception.description);
        return result.value;
    };

    const commands = {
        open: (url) => send('Page.navigate', { url }, sessionId).then(() => ''),
        // Waits for the page to show text that matches.
        see: async (pattern) => {
            const until = Date.now() + 20000;
            let shown = '';
            while (Date.now() < until) {
                // Fails while one page is giving way to the next.
                shown = await evaluate('document.body?.innerText').catch(() => '') ?? '';
                if (new RegExp(pattern).test(shown)) return '';
                await sleep(20);
            }
            throw new Error(`the page shows: ${shown}`);
        },
        // Clicks the page's button with the mouse.
        press: async () => {
            const middle = await evaluate(`(() => {
                const box = document.querySelector('button').getBoundingClientRect();
                return { x: box.x + box.width / 2, y: box.y + box.height / 2 };
            })()`);
            for (const type of ['mousePressed', 'mouseReleased']) {
                await send('Input.dispatchMouseEvent',
                           { type, ...middle, button: 'left', clickCount: 1 }, sessionId);
            }
            return '';
        },
        // With no token, Apple's window is closed without a sign-in.
        apple: (token) => evaluate(`appleAnswers(${JSON.stringify(token)})`).then(() => ''),
        history: async () => {
            const { entries } = await send('Page.getNavigationHistory', {}, sessionId);
            return entries.map((entry) => entry.url).join(' ');
        },
        // Writes the profile to disk.
        close: async () => {
            await send('Browser.close');
            await exited;
            return '';
        },
        refused: async () => refused.join(' '),
    };

    console.log(daemonProxy);
    for await (const line of readline.createInterface({ input: process.stdin })) {
        const [command, ...rest] = line.split(' ');
        const answer = await commands[command](rest.join(' '))
            .then((said) => `ok ${said}`, (error) => `error ${error.message}`);
        console.log(answer.replaceAll('\n', ' '));
    }
    browser.kill();
    await exited;
    process.exit();
}

main().catch((error) => {
    console.error(error);
    process.exit(1);
});
