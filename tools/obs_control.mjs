// node tools/obs_control.mjs [--url ws://127.0.0.1:4455] setup [--assets DIR] | scene A|B | start | stop | status
import { createHash, randomUUID } from 'node:crypto';
import { mkdirSync, readFileSync, statSync, writeFileSync } from 'node:fs';
import { isAbsolute, join, resolve } from 'node:path';
import { setTimeout as sleep } from 'node:timers/promises';
import { parseArgs } from 'node:util';

const name = 'StreamRelay-M15';
const video = {
    baseWidth: 1280, baseHeight: 720, outputWidth: 1280, outputHeight: 720,
    fpsNumerator: 30, fpsDenominator: 1,
};

function authenticate({ salt, challenge }) {
    const sha = value => createHash('sha256').update(value).digest('base64');
    let password;
    try {
        const file = join(process.env.APPDATA, 'obs-studio/plugin_config/obs-websocket/config.json');
        const json = readFileSync(file, 'utf8').replace(/^\uFEFF/, '');
        password = JSON.parse(json).server_password;
    } catch {
        // JSON parse errors could contain a snippet of the config.
        throw new Error('Cannot read the OBS WebSocket config under APPDATA');
    }
    if (!password || typeof password !== 'string') {
        throw new Error('Missing OBS WebSocket password');
    }
    return sha(sha(password + salt) + challenge);
}

// Commands are sequential. Arm the response listener before each send.
function exchange(socket, expected, message, timeout = 15000) {
    return new Promise((resolve, reject) => {
        const controller = new AbortController();
        const options = { signal: controller.signal };
        const timer = setTimeout(() => fail('OBS response timed out'), timeout);
        function cleanup() {
            controller.abort();
            clearTimeout(timer);
        }
        function fail(reason) {
            cleanup();
            reject(new Error(reason));
        }
        socket.addEventListener('error', () => fail('OBS WebSocket connection failed'), options);
        socket.addEventListener('close', e => fail('OBS WebSocket closed with code ' + e.code), options);
        socket.addEventListener('message', e => {
            let packet;
            try {
                packet = JSON.parse(e.data);
            } catch {
                return fail('Invalid OBS WebSocket response');
            }
            if (packet.op === 5) return;
            if (packet.op !== expected) return fail('Unexpected OBS opcode ' + packet.op);
            cleanup();
            resolve(packet.d);
        }, options);
        if (message) {
            if (socket.readyState !== 1) return fail('OBS WebSocket is not open');
            socket.send(JSON.stringify(message));
        }
    });
}

async function identify(socket) {
    const hello = await exchange(socket, 0);
    const d = { rpcVersion: 1, eventSubscriptions: 0 };
    if (hello.authentication) d.authentication = authenticate(hello.authentication);
    await exchange(socket, 2, { op: 1, d });
    return async (requestType, requestData = {}, timeout) => {
        const requestId = randomUUID();
        const response = await exchange(socket, 7, {
            op: 6, d: { requestType, requestId, requestData },
        }, timeout);
        if (response.requestId !== requestId) throw new Error('Mismatched OBS request ID');
        const status = response.requestStatus;
        if (!status.result) {
            throw new Error([requestType, status.code, status.comment].join(' ').trim());
        }
        return response.responseData;
    };
}

async function select_current(request, type) {
    const profile = type === 'Profile';
    const list = 'Get' + type + 'List';
    const current = 'current' + type + 'Name';
    const field = profile ? 'profileName' : 'sceneCollectionName';
    let state = await request(list);
    if (!state[profile ? 'profiles' : 'sceneCollections'].includes(name)) {
        await request('Create' + type, { [field]: name });
        state = await request(list);
    }
    if (state[current] !== name) {
        await request('SetCurrent' + type, { [field]: name });
        state = await request(list);
    }
    // Never write settings into another profile/collection if switching failed.
    if (state[current] !== name) throw new Error('OBS did not switch ' + type + ' to ' + name);
}

async function setup(request, assets, gopMs) {
    const scenes = [['A', 0xFF0000FF, 440], ['B', 0xFFFF0000, 880]];
    if (!Number.isInteger(gopMs) || gopMs < 100 || gopMs > 10000) {
        throw new Error('GOP milliseconds must be an integer from 100 through 10000');
    }
    const gopFrames = Math.max(1, Math.round(gopMs * video.fpsNumerator / video.fpsDenominator / 1000));
    const x264opts = `keyint=${gopFrames} min-keyint=${gopFrames} scenecut=0`;
    const tone = hz => join(assets, 'tone_' + hz + '.wav');
    for (const [, , hz] of scenes) {
        if (!statSync(tone(hz)).isFile()) throw new Error('Missing tone file ' + tone(hz));
    }
    await select_current(request, 'Profile');
    for (const [parameterCategory, parameterName, parameterValue] of [
        ['Output', 'Mode', 'Advanced'],
        ['AdvOut', 'Encoder', 'obs_x264'],
        ['AdvOut', 'ApplyServiceSettings', 'false'],
        ['AdvOut', 'TrackIndex', '1'],
        ['AdvOut', 'Track1Bitrate', '160'],
        ['AdvOut', 'FFVGOPSize', String(gopFrames)],
        ['SimpleOutput', 'StreamEncoder', 'x264'],
        ['SimpleOutput', 'VBitrate', '2500'],
        ['SimpleOutput', 'ABitrate', '160'],
        ['SimpleOutput', 'Preset', 'veryfast'],
        ['SimpleOutput', 'UseAdvanced', 'true'],
        ['SimpleOutput', 'x264Settings', `keyint=${gopFrames} min-keyint=${gopFrames} scenecut=0`],
        ['AdvOut', 'x264Settings', `keyint=${gopFrames} min-keyint=${gopFrames} scenecut=0`],
        ['Audio', 'SampleRate', '48000'],
    ]) {
        await request('SetProfileParameter', { parameterCategory, parameterName, parameterValue });
    }
    await request('SetVideoSettings', video);
    // OBS Advanced mode reads x264 keyint_sec/bitrate from streamEncoder.json in the profile dir.
    const profileDir = join(process.env.APPDATA, 'obs-studio/basic/profiles/StreamRelayM15');
    mkdirSync(profileDir, { recursive: true });
    writeFileSync(
        join(profileDir, 'streamEncoder.json'),
        JSON.stringify({ bitrate: 2500, keyint_sec: 1, x264opts, preset: 'veryfast', rate_control: 'CBR' }) + '\n',
        'utf8',
    );
    await request('SetStreamServiceSettings', {
        streamServiceType: 'rtmp_custom',
        streamServiceSettings: { server: 'rtmp://127.0.0.1:1935/live', key: 'demo', use_auth: false },
    });
    await request('SetOutputSettings', {
        outputName: 'adv_stream',
        outputSettings: {
            keyint_sec: 1,
            x264opts,
        },
    });

    await select_current(request, 'SceneCollection');
    const special = await request('GetSpecialInputs');
    for (const id of ['desktop1', 'desktop2', 'mic1', 'mic2', 'mic3', 'mic4']) {
        if (special[id]) await request('SetInputMute', { inputName: special[id], inputMuted: true });
    }
    const existing = (await request('GetSceneList')).scenes;
    const inputs = (await request('GetInputList')).inputs;
    for (const [label, color, hz] of scenes) {
        const sceneName = 'M15-' + label;
        if (!existing.some(scene => scene.sceneName === sceneName)) {
            await request('CreateScene', { sceneName });
        }
        const { sceneItems } = await request('GetSceneItemList', { sceneName });
        async function ensure_input(suffix, inputKind, inputSettings) {
            const inputName = sceneName + '-' + suffix;
            const input = inputs.find(item => item.inputName === inputName);
            if (!input) {
                await request('CreateInput', {
                    sceneName, inputName, inputKind, inputSettings, sceneItemEnabled: true,
                });
                return;
            }
            if (input.inputKind !== inputKind) throw new Error('Unexpected input type for ' + inputName);
            await request('SetInputSettings', { inputName, inputSettings, overlay: true });
            const item = sceneItems.find(item => item.sourceName === inputName);
            if (!item) {
                await request('CreateSceneItem', { sceneName, sourceName: inputName, sceneItemEnabled: true });
            } else if (!item.sceneItemEnabled) {
                await request('SetSceneItemEnabled', {
                    sceneName, sceneItemId: item.sceneItemId, sceneItemEnabled: true,
                });
            }
        }

        await ensure_input('Background', 'color_source_v3', { color, width: 1280, height: 720 });
        // Default top-left placement keeps the 64x64 sampling region clear.
        await ensure_input('Title', 'text_gdiplus_v3', {
            text: label, font: { face: 'Arial', size: 200, style: 'Regular', flags: 0 }, color: 0xFFFFFF,
        });
        await ensure_input('Tone', 'ffmpeg_source', {
            is_local_file: true, local_file: tone(hz), looping: true, restart_on_activate: true,
        });
        await request('SetInputMute', { inputName: sceneName + '-Tone', inputMuted: false });
    }
    await request('SetCurrentProgramScene', { sceneName: 'M15-A' });
    console.log(name, `720p30, x264 2500 kbps, GOP ${gopMs} ms (${gopFrames} frames), AAC 160 kbps at 48 kHz, M15-A 440 Hz, M15-B 880 Hz`);
}

async function set_stream(request, active) {
    await request(active ? 'StartStream' : 'StopStream');
    const deadline = performance.now() + 15000;
    while (performance.now() < deadline) {
        const status = await request('GetStreamStatus', {}, deadline - performance.now());
        if (status.outputActive === active) {
            console.log(new Date().toISOString(), active ? 'active' : 'inactive');
            return;
        }
        await sleep(Math.min(200, deadline - performance.now()));
    }
    throw new Error('OBS stream state did not change within 15 seconds');
}

async function main() {
    const { values, positionals } = parseArgs({
        allowPositionals: true,
        options: {
            url: { type: 'string', default: 'ws://127.0.0.1:4455' },
            assets: { type: 'string' },
            'gop-ms': { type: 'string', default: '500' },
        },
    });
    const [command, scene] = positionals;
    if (!['setup', 'scene', 'start', 'stop', 'status'].includes(command) ||
        (command === 'scene' ? positionals.length !== 2 || !['A', 'B'].includes(scene) : positionals.length !== 1)) {
        throw new Error('Use setup [--assets DIR], scene A|B, start, stop or status [--url WS_URL]');
    }
    if (command === 'setup' && !values.assets) {
        const cache = process.env.CACHE_ROOT;
        if (!cache || !isAbsolute(cache)) throw new Error('Set CACHE_ROOT to an absolute path or pass --assets.');
        values.assets = join(cache, 'Packages/StreamRelay/m15');
    }
    const socket = new WebSocket(values.url);
    try {
        const request = await identify(socket);
        if (command === 'setup') {
            const gopMs = Number(values['gop-ms']);
            await setup(request, resolve(values.assets), gopMs);
        } else if (command === 'scene') {
            await request('SetCurrentProgramScene', { sceneName: 'M15-' + scene });
            console.log('M15-' + scene);
        } else if (command === 'status') {
            const { outputActive, outputBytes, outputSkippedFrames, outputTotalFrames, outputDuration } =
                await request('GetStreamStatus');
            const current = await request('GetCurrentProgramScene');
            const { obsVersion } = await request('GetVersion');
            console.log(JSON.stringify({
                outputActive, outputBytes, outputSkippedFrames, outputTotalFrames, outputDuration,
                currentProgramSceneName: current.sceneName ?? current.currentProgramSceneName, obsVersion,
            }));
        } else {
            await set_stream(request, command === 'start');
        }
    } finally {
        socket.close();
    }
}

try {
    await main();
} catch (error) {
    console.error(error.message);
    process.exitCode = 1;
}
