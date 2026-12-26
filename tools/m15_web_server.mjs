// node tools/m15_web_server.mjs --launch --query "mode=first-frame&runs=30"
import { spawn, spawnSync } from 'node:child_process';
import { appendFileSync, mkdirSync, readFileSync } from 'node:fs';
import { createServer } from 'node:http';
import { dirname, isAbsolute, join } from 'node:path';
import { parseArgs } from 'node:util';

const cache = process.env.CACHE_ROOT;
if (!cache || !isAbsolute(cache)) throw new Error('Set CACHE_ROOT to an absolute path first.');
const packages = join(cache, 'Packages/StreamRelay');
const { values } = parseArgs({
    options: {
        port: { type: 'string', default: '8090' },
        out: { type: 'string', default: join(cache, 'TestResults/StreamRelay/m15/flvjs.jsonl') },
        launch: { type: 'boolean', default: false },
        headless: { type: 'boolean', default: false },
        query: { type: 'string', default: '' },
        'timeout-s': { type: 'string', default: '1800' },
    },
});
const port = Number(values.port);
const timeout = Number(values['timeout-s']) * 1000;
if (!Number.isInteger(port) || port < 1 || port > 65535) throw new Error('Invalid --port');
if (!(timeout >= 1 && timeout <= 2147483647)) throw new Error('Invalid --timeout-s');

const origin = 'http://127.0.0.1:' + port;
const page = readFileSync(join(import.meta.dirname, 'flvjs_probe.html'));
const library = readFileSync(join(packages, 'players/flv.js-1.6.2/package/dist/flv.min.js'));
mkdirSync(dirname(values.out), { recursive: true });
let chrome;
let timer;
let closing = false;

async function handle_request(req, res) {
    const path = req.url.split('?')[0];
    res.setHeader('Cache-Control', 'no-store');
    if (req.method === 'GET' && path === '/') {
        return res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8' }).end(page);
    }
    if (req.method === 'GET' && path === '/flv.min.js') {
        return res.writeHead(200, { 'Content-Type': 'text/javascript; charset=utf-8' }).end(library);
    }
    if (req.method !== 'POST' || !['/result', '/done'].includes(path)) {
        return res.writeHead(404).end();
    }
    if (req.headers.origin && req.headers.origin !== origin) {
        return res.writeHead(403).end();
    }
    if (path === '/done') {
        const failed = req.url === '/done?failed=1';
        if (failed) console.error('Probe could not complete. Check query parameters and result delivery.');
        res.once('finish', () => shutdown(failed ? 1 : 0));
        return res.writeHead(200).end('done');
    }

    let record;
    try {
        req.setEncoding('utf8');
        let body = '';
        for await (const chunk of req) {
            body += chunk;
            if (body.length > 65536) return res.writeHead(413).end();
        }
        record = JSON.parse(body);
        if (!record || typeof record !== 'object' || Array.isArray(record)) {
            return res.writeHead(400).end();
        }
    } catch {
        return res.writeHead(400).end();
    }
    try {
        appendFileSync(values.out, JSON.stringify(record) + '\n', 'utf8');
    } catch (error) {
        console.error('Cannot write result', error.message);
        res.once('finish', () => shutdown(1));
        return res.writeHead(500).end();
    }
    console.log('flvjs', record.mode, 'run', record.run, 'ok', record.ok,
        'first_frame_ms', record.first_frame_ms, 'frames', record.frames);
    res.writeHead(200).end('ok');
}

function shutdown(code) {
    if (closing) return;
    closing = true;
    clearTimeout(timer);
    server.close();
    server.closeAllConnections();
    if (chrome?.pid && chrome.exitCode === null) {
        // Target only the process tree launched with our dedicated profile.
        const result = spawnSync('taskkill', ['/T', '/F', '/PID', String(chrome.pid)], {
            windowsHide: true, timeout: 10000, stdio: 'ignore',
        });
        if (result.status !== 0) {
            console.error('Could not close the Chrome process tree', chrome.pid);
            chrome.unref();
            code = 1;
        }
    }
    process.exitCode = code;
}

const server = createServer(handle_request);
server.on('error', error => {
    console.error('Probe server failed', error.message);
    shutdown(1);
});
process.once('SIGINT', () => shutdown(1));
process.once('SIGTERM', () => shutdown(1));
server.listen(port, '127.0.0.1', () => {
    console.log('M1.5 probe', origin, 'output', values.out);
    timer = setTimeout(() => {
        console.error('Probe timed out before /done');
        shutdown(1);
    }, timeout);
    if (!values.launch) return;
    const chromeArgs = [
        '--user-data-dir=' + join(cache, 'Temp/StreamRelay/chrome-m15'),
        '--autoplay-policy=no-user-gesture-required',
        '--disable-backgrounding-occluded-windows',
        '--disable-renderer-backgrounding',
        '--disable-background-timer-throttling',
        '--no-first-run', '--no-default-browser-check', '--new-window', '--window-size=1400,900',
    ];
    if (values.headless) chromeArgs.push('--headless=new');
    chromeArgs.push(origin + '/?' + values.query.replace(/^\?/, ''));
    chrome = spawn('C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe', chromeArgs, { stdio: 'ignore' });
    chrome.once('error', error => {
        console.error('Chrome launch failed', error.message);
        shutdown(1);
    });
    chrome.once('exit', () => {
        if (closing) return;
        console.error('Chrome exited before /done. Check that the M1.5 profile is free.');
        shutdown(1);
    });
});
