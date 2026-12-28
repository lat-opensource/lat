#!/usr/bin/env node
"use strict";

// CDP observes application state and manages tabs; page input goes through XTest.
const crypto = require("node:crypto");
const fs = require("node:fs");
const path = require("node:path");
const {execFileSync} = require("node:child_process");
const {setTimeout: sleep} = require("node:timers/promises");

const run = process.env.CHROME_ACTION_RUN;
const profile = process.env.CHROME_ACTION_PROFILE;
const input = process.env.CHROME_XTEST_INPUT;
const xwd = process.env.CHROME_XWD || "xwd";
const cdpTimeout = Number(process.env.CHROME_CDP_TIMEOUT_MS || 60000);
const expectedHash = "cba25d705da1703d35df9f1f0490422f60f2489fc5edac84cff60900fd3e4c39";

async function until(description, probe, timeout) {
    const deadline = Date.now() + timeout;
    let failure;
    do {
        try {
            const value = await probe();
            if (value) return value;
        } catch (error) {
            failure = error;
        }
        await sleep(150);
    } while (Date.now() < deadline);
    throw new Error(`Timed out waiting for ${description}`, {cause: failure});
}

function tool(command, args) {
    return execFileSync(command, args, {encoding: "utf8", timeout: 10000});
}

function evidence(name, data) {
    fs.writeFileSync(path.join(run, `${name}.json`), JSON.stringify(data, null, 2));
}

function executionBoundary(name) {
    if (!process.env.CHROME_PE_EXECUTION_LOG) return;
    const offset = fs.statSync(process.env.CHROME_PE_EXECUTION_LOG).size;
    fs.appendFileSync(path.join(run, "execution-phases.jsonl"), JSON.stringify({
        name, time:process.hrtime.bigint().toString(), offset
    }) + "\n");
}

async function connect(address, target, WebSocketImpl = WebSocket) {
    const url = new URL(address);
    if (url.protocol !== "ws:" || url.hostname !== "127.0.0.1") {
        throw new Error("Expected a loopback DevTools socket");
    }
    const ws = new WebSocketImpl(url);
    const pending = new Map();
    let next = 0;
    ws.addEventListener("message", ({data}) => {
        const message = JSON.parse(data);
        pending.get(message.id)?.(message);
    });
    await new Promise((resolve, reject) => {
        const timer = setTimeout(() => {
            reject(new Error(`DevTools connection timed out: ${target}`));
            ws.close();
        }, Math.min(cdpTimeout, 30000));
        ws.addEventListener("open", () => {clearTimeout(timer); resolve();}, {once: true});
        ws.addEventListener("error", event => {
            clearTimeout(timer);
            reject(new Error(`DevTools connection failed: ${target}`, {cause: event.error}));
        }, {once: true});
    });
    return {
        call(method, params = {}, timeout = cdpTimeout, sessionId) {
            return new Promise((resolve, reject) => {
                const id = ++next;
                const timer = setTimeout(() => {
                    pending.delete(id);
                    reject(new Error(`DevTools command timed out: ${method}${sessionId ? ` (${sessionId})` : ""}`));
                }, timeout);
                pending.set(id, message => {
                    if (message.sessionId !== sessionId) return;
                    clearTimeout(timer);
                    pending.delete(id);
                    if (message.error) reject(new Error(`${method}: ${message.error.message}`));
                    else resolve(message.result);
                });
                ws.send(JSON.stringify({id, method, params, sessionId}));
            });
        },
        close() {ws.close();}
    };
}

async function attachPage(browser, targetId) {
    const {sessionId} = await browser.call("Target.attachToTarget", {targetId, flatten: true});
    if (typeof sessionId !== "string" || !sessionId) {
        throw new Error(`DevTools did not assign a session for target ${targetId}`);
    }
    return {call: (method, params, timeout) => browser.call(method, params, timeout, sessionId)};
}

async function evaluate(page, expression) {
    const reply = await page.call("Runtime.evaluate", {expression, returnByValue: true});
    if (reply.exceptionDetails) throw new Error(reply.exceptionDetails.text);
    return reply.result.value;
}

async function endpoint(base, resource) {
    let response;
    try {
        response = await fetch(base + resource, {signal: AbortSignal.timeout(10000)});
    } catch (cause) {
        throw new Error(`DevTools discovery failed: ${resource}`, {cause});
    }
    if (!response.ok) throw new Error(`${resource}: HTTP ${response.status}`);
    return response.json();
}

async function exerciseTabs(browser, page, originalId, url, record = evidence) {
    const {targetId} = await browser.call("Target.createTarget", {url});
    if (typeof targetId !== "string" || !targetId) {
        throw new Error("DevTools did not create a tab target");
    }
    record("created-tab", {id: targetId, url});
    const tab = await attachPage(browser, targetId);
    await until("new tab JavaScript", () => evaluate(tab,
        "document.title === 'GOAL10-TAB-READY' && document.querySelector('#tab').textContent === 'tab-ready'"), 30000);
    await browser.call("Target.activateTarget", {targetId});
    await until("second tab activation", () => evaluate(tab, "!document.hidden"), 5000);
    await browser.call("Target.activateTarget", {targetId: originalId});
    await until("first tab reactivation", () => evaluate(page, "!document.hidden"), 5000);
    await browser.call("Target.closeTarget", {targetId});
    await until("tab closure", async () => {
        const {targetInfos} = await browser.call("Target.getTargets");
        return !targetInfos.some(info => info.targetId === targetId);
    }, 5000);
}

async function dismissRestore(window, {runTool = tool, pause = sleep, save = evidence} = {}) {
    const attempts = [];
    let quiet = false;
    for (let attempt = 0; attempt < 20; attempt++) {
        const tree = runTool("xwininfo", ["-root", "-tree"]);
        const candidates = tree.split("\n").filter(line => line.includes('"Restore pages?"'));
        let visible;
        for (const line of candidates) {
            const id = line.trim().match(/^0x[0-9a-f]+/i)?.[0];
            if (!id) continue;
            try {
                if (/Map State:\s+IsViewable/.test(runTool("xwininfo", ["-id", id]))) {
                    visible = id;
                    break;
                }
            } catch (error) {
                if (!/BadWindow|BadDrawable|No such window/.test(String(error.stderr))) throw error;
            }
        }
        if (!visible) {
            if (quiet) return;
            runTool(input, ["focus", window]);
            quiet = true;
        } else {
            quiet = false;
            runTool(input, ["close", visible]);
            attempts.push({window: visible, command: "WM_DELETE_WINDOW", attempt});
            save("restore-dismiss-events", attempts);
        }
        await pause(250);
    }
    throw new Error("Restore pages dialog remained visible after native window-manager close");
}

async function click(page, selector) {
    let tree = tool("xwininfo", ["-root", "-tree"]);
    fs.writeFileSync(path.join(run, "window-tree.txt"), tree);
    const line = tree.split("\n").find(line => line.includes("WINCHROME-JS-14") || line.includes("GOAL10-INPUT-codex"));
    const window = line?.trim().match(/^0x[0-9a-f]+/i)?.[0];
    if (!window) throw new Error("Chrome X11 window not found");
    tool(input, ["focus", window]);
    try {
        await until("first contentful paint", () => evaluate(page,
            "document.readyState === 'complete' && window.goal10FrameTicks >= 2 && performance.getEntriesByName('first-contentful-paint').length > 0"), 120000);
    } catch (error) {
        try {
            const state = await page.call("Runtime.evaluate", {expression: "({url:location.href,title:document.title,visibility:document.visibilityState,focus:document.hasFocus(),frames:window.goal10FrameTicks,paint:performance.getEntriesByType('paint')})", returnByValue: true}, 5000);
            evidence("paint-failure", state.result.value ?? state);
        } catch (diagnosticError) {
            evidence("paint-failure", {diagnosticError: String(diagnosticError)});
        }
        throw error;
    }
    await dismissRestore(window);
    const windowInfo = tool("xwininfo", ["-id", window]);
    const originMatch = windowInfo.match(/Absolute upper-left X:\s*(-?\d+)[\s\S]*Absolute upper-left Y:\s*(-?\d+)/);
    if (!originMatch) throw new Error("Chrome X11 window position missing");
    const origin = {x:Number(originMatch[1]),y:Number(originMatch[2])};
    const geometry = await evaluate(page, `(() => {
        const box = document.querySelector(${JSON.stringify(selector)}).getBoundingClientRect();
        const marker = document.querySelector('#display-proof').getBoundingClientRect();
        return {target:{x:box.x+box.width/2,y:box.y+box.height/2},marker:{x:marker.x,y:marker.y}};
    })()`);
    const paint = await evaluate(page, "({frames:goal10FrameTicks,fcp:performance.getEntriesByName('first-contentful-paint')[0].startTime})");
    const capture = path.join(run, `ready-${selector.slice(1)}.xwd`);
    const target = selector.slice(1);
    let marker;
    try {
        marker = await until("visible native window", () => {
            tool(xwd, ["-silent", "-id", window, "-out", capture]);
            const output = tool("python3", [path.join(__dirname, "check-window.py"), capture]);
            const match = output.match(/visible at (\d+),(\d+)/);
            return match && {x:Number(match[1]),y:Number(match[2])};
        }, 30000);
    } catch (error) {
        const failure = {selector, window, origin, geometry, paint, nativeCapture: capture};
        try {
            const result = await page.call("Page.captureScreenshot", {format: "png", fromSurface: true}, 5000);
            failure.pageCapture = `failed-${target}-page.png`;
            fs.writeFileSync(path.join(run, failure.pageCapture), Buffer.from(result.data, "base64"));
        } catch (diagnosticError) {
            failure.diagnosticError = String(diagnosticError);
        }
        evidence(`native-paint-failure-${target}`, failure);
        throw error;
    }
    const screen = {
        x: Math.round(origin.x + marker.x - geometry.marker.x + geometry.target.x),
        y: Math.round(origin.y + marker.y - geometry.marker.y + geometry.target.y)
    };
    evidence(`native-input-${selector.slice(1)}`, {selector, window, origin, marker, geometry, screen});
    const tries = [];
    executionBoundary(`${selector}:begin`);
    for (let attempt = 0; attempt < 5; attempt++) {
        const before = await evaluate(page, "({down:goal10Events.mousedown.length,click:goal10Events.click.length})");
        tool(input, ["click", String(screen.x), String(screen.y)]);
        try {
            const events = await until("real mouse click", () => evaluate(page, `(() => {
                const down = goal10Events.mousedown.slice(${before.down}).find(e => e.trusted && e.target === ${JSON.stringify(target)});
                const click = goal10Events.click.slice(${before.click}).find(e => e.trusted && e.target === ${JSON.stringify(target)});
                return down && click ? {down,click} : null;
            })()`), 2000);
            executionBoundary(`${selector}:end`);
            return {selector, screen, origin, marker, paint, attempt, events};
        } catch (error) {
            tries.push(await evaluate(page, "goal10Events"));
        }
    }
    evidence("input-target-failure", {selector, geometry, screen, tries});
    throw new Error(`Real XTest click missing: ${selector}`);
}

async function main() {
    if (!run || !profile || !input) {
        throw new Error("CHROME_ACTION_RUN, CHROME_ACTION_PROFILE and CHROME_XTEST_INPUT are required");
    }
    const port = Number(fs.readFileSync(path.join(profile, "DevToolsActivePort"), "utf8").split(/\s+/)[0]);
    if (!Number.isInteger(port) || port < 1 || port > 65535) throw new Error("Invalid DevTools port");
    const devtools = `http://127.0.0.1:${port}`;
    const targets = await endpoint(devtools, "/json/list");
    const target = targets.find(item => item.type === "page" && new URL(item.url).hostname === "127.0.0.1");
    if (!target) throw new Error("Fixture page not found");
    const base = new URL(target.url).origin + "/";
    const browserInfo = await endpoint(devtools, "/json/version");
    const browser = await connect(browserInfo.webSocketDebuggerUrl, "browser");
    try {
        evidence("browser-version", browserInfo);
        const page = await attachPage(browser, target.id);
        await page.call("Runtime.enable");
        await page.call("Page.enable");
        await browser.call("Target.activateTarget", {targetId: target.id});
        await page.call("Page.bringToFront");
        const clicks = [await click(page, "#name")];
        executionBoundary("keyboard:begin");
        tool(input, ["type", "codex"]);
        await until("keyboard input", () => evaluate(page, "document.querySelector('#name').value === 'codex'"), 5000);
        const inputEvents = await evaluate(page, "goal10Events");
        executionBoundary("keyboard:end");
        clicks.push(await click(page, "#apply"));
        await until("input result", () => evaluate(page, "document.title === 'GOAL10-INPUT-codex' && document.querySelector('#result').textContent === 'hello codex'"), 5000);
        await page.call("Page.navigate", {url: base + "?nav=1"});
        await until("navigation", () => evaluate(page,
            "location.search === '?nav=1' && document.readyState === 'complete' && document.title === 'WINCHROME-JS-14'"), 30000);
        await exerciseTabs(browser, page, target.id, base + "tab");

        const downloads = path.join(run, "downloads");
        fs.mkdirSync(downloads);
        await browser.call("Browser.setDownloadBehavior", {
            behavior: "allow", downloadPath: "Z:" + downloads.replaceAll("/", "\\")
        });
        await page.call("Page.navigate", {url: base});
        await until("download page", () => evaluate(page,
            "location.search === '' && document.readyState === 'complete' && document.title === 'WINCHROME-JS-14'"), 30000);
        executionBoundary("download:begin");
        clicks.push(await click(page, "#download"));
        const downloaded = await until("completed download", () => {
            const file = path.join(downloads, "goal10-fixture.bin");
            return fs.existsSync(file) && !fs.existsSync(file + ".crdownload") && file;
        }, 30000);
        const bytes = fs.readFileSync(downloaded);
        const hash = crypto.createHash("sha256").update(bytes).digest("hex");
        executionBoundary("download:end");
        if (bytes.length !== 90112 || hash !== expectedHash) throw new Error("Download content mismatch");
        if (!inputEvents.keydown.join("").includes("codex")) throw new Error("Real keydown evidence missing");
        evidence("action-result", {
            typed: "codex", clicks, inputEvents, inputPaths: {mouse:"xtest-device",keyboard:"xtest"},
            keyboardFallback: false, domClickFallback: false, domDownloadFallback: false,
            navigation: true, tab: "GOAL10-TAB-READY", download: {path:downloaded,size:bytes.length,sha256:hash}
        });
        console.log(`GOAL10_ACTION_OK download=${hash}`);
    } finally {
        browser.close();
    }
}

module.exports = {attachPage, connect, dismissRestore, exerciseTabs};
if (require.main === module) {
    main().catch(error => {
        console.error(error.stack);
        if (error.cause) console.error(error.cause.stack || error.cause);
        process.exit(1);
    });
}
