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

async function connect(address) {
    const url = new URL(address);
    if (url.protocol !== "ws:" || url.hostname !== "127.0.0.1") {
        throw new Error("Expected a loopback DevTools socket");
    }
    const ws = new WebSocket(url);
    const pending = new Map();
    let next = 0;
    ws.addEventListener("message", ({data}) => {
        const message = JSON.parse(data);
        pending.get(message.id)?.(message);
    });
    await new Promise((resolve, reject) => {
        const timer = setTimeout(() => {
            ws.close();
            reject(new Error("DevTools connection timed out"));
        }, 10000);
        ws.addEventListener("open", () => {clearTimeout(timer); resolve();}, {once: true});
        ws.addEventListener("error", () => {clearTimeout(timer); reject(new Error("DevTools connection failed"));}, {once: true});
    });
    return {
        call(method, params = {}) {
            return new Promise((resolve, reject) => {
                const id = ++next;
                const timer = setTimeout(() => {
                    pending.delete(id);
                    reject(new Error(`DevTools command timed out: ${method}`));
                }, 15000);
                pending.set(id, message => {
                    clearTimeout(timer);
                    pending.delete(id);
                    if (message.error) reject(new Error(`${method}: ${message.error.message}`));
                    else resolve(message.result);
                });
                ws.send(JSON.stringify({id, method, params}));
            });
        },
        close() {ws.close();}
    };
}

async function evaluate(page, expression) {
    const reply = await page.call("Runtime.evaluate", {expression, returnByValue: true});
    if (reply.exceptionDetails) throw new Error(reply.exceptionDetails.text);
    return reply.result.value;
}

async function endpoint(base, resource, method = "GET") {
    const response = await fetch(base + resource, {method, signal: AbortSignal.timeout(10000)});
    if (!response.ok) throw new Error(`${resource}: HTTP ${response.status}`);
    const body = await response.text();
    return body.startsWith("{") || body.startsWith("[") ? JSON.parse(body) : body;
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
        evidence("paint-failure", await evaluate(page, "({url:location.href,title:document.title,visibility:document.visibilityState,focus:document.hasFocus(),frames:window.goal10FrameTicks,paint:performance.getEntriesByType('paint')})"));
        throw error;
    }
    tree = tool("xwininfo", ["-root", "-tree"]);
    const restore = tree.split("\n").find(line => line.includes('"Restore pages?"'));
    if (restore) {
        fs.writeFileSync(path.join(run, "restore-dialog.txt"), tree);
        const restoreWindow = restore.trim().match(/^0x[0-9a-f]+/i)[0];
        const info = tool("xwininfo", ["-id", restoreWindow]);
        if (/Map State:\s+IsViewable/.test(info)) {
            const x = Number(info.match(/Absolute upper-left X:\s+(-?\d+)/)[1]);
            const y = Number(info.match(/Absolute upper-left Y:\s+(-?\d+)/)[1]);
            const width = Number(info.match(/Width:\s+(\d+)/)[1]);
            const point = {x:x + width - 34,y:y + 36};
            tool(input, ["focus", restoreWindow]);
            tool(input, ["click", String(point.x), String(point.y)]);
            evidence("restore-close-click", {window:restoreWindow,point});
            tool(input, ["focus", window]);
        }
    }
    const geometry = await evaluate(page, `(() => {
        const box = document.querySelector(${JSON.stringify(selector)}).getBoundingClientRect();
        const marker = document.querySelector('#display-proof').getBoundingClientRect();
        return {target:{x:box.x+box.width/2,y:box.y+box.height/2},marker:{x:marker.x,y:marker.y}};
    })()`);
    const paint = await evaluate(page, "({frames:goal10FrameTicks,fcp:performance.getEntriesByName('first-contentful-paint')[0].startTime})");
    const capture = path.join(run, `ready-${selector.slice(1)}.xwd`);
    const marker = await until("visible native window", () => {
        tool("xwd", ["-silent", "-root", "-out", capture]);
        const output = tool("python3", [path.join(__dirname, "check-window.py"), capture]);
        const match = output.match(/visible at (\d+),(\d+)/);
        return match && {x:Number(match[1]),y:Number(match[2])};
    }, 30000);
    const target = selector.slice(1);
    const screen = {
        x: Math.round(marker.x - geometry.marker.x + geometry.target.x),
        y: Math.round(marker.y - geometry.marker.y + geometry.target.y)
    };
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
            return {selector, screen, marker, paint, attempt, events};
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
    const sockets = [];
    try {
        const page = await connect(target.webSocketDebuggerUrl);
        sockets.push(page);
        await page.call("Runtime.enable");
        await page.call("Page.enable");
        await endpoint(devtools, `/json/activate/${target.id}`, "PUT");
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
        const newTab = await endpoint(devtools, `/json/new?${encodeURIComponent(base + "tab")}`, "PUT");
        const tab = await connect(newTab.webSocketDebuggerUrl);
        sockets.push(tab);
        await until("new tab JavaScript", () => evaluate(tab,
            "document.title === 'GOAL10-TAB-READY' && document.querySelector('#tab').textContent === 'tab-ready'"), 30000);
        await endpoint(devtools, `/json/activate/${newTab.id}`, "PUT");
        await until("second tab activation", () => evaluate(tab, "!document.hidden"), 5000);
        await endpoint(devtools, `/json/activate/${target.id}`, "PUT");
        await until("first tab reactivation", () => evaluate(page, "!document.hidden"), 5000);
        await endpoint(devtools, `/json/close/${newTab.id}`, "PUT");
        await until("tab closure", async () =>
            !(await endpoint(devtools, "/json/list")).some(item => item.id === newTab.id), 5000);

        const browserInfo = await endpoint(devtools, "/json/version");
        const browser = await connect(browserInfo.webSocketDebuggerUrl);
        sockets.push(browser);
        evidence("browser-version", browserInfo);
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
        for (const socket of sockets) socket.close();
    }
}

main().catch(error => {
    console.error(error.stack);
    if (error.cause) console.error(error.cause.stack || error.cause);
    process.exitCode = 1;
});
