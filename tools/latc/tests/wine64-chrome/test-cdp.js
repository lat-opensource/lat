"use strict";
const assert = require("node:assert/strict");
const {attachPage, connect, exerciseTabs} = require("./actions.js");

class Socket extends EventTarget {
    constructor(url) {
        super();
        assert.equal(url.hostname, "127.0.0.1");
        queueMicrotask(() => this.dispatchEvent(new Event("open")));
    }

    reply(message) {
        this.dispatchEvent(new MessageEvent("message", {data: JSON.stringify(message)}));
    }

    send(data) {
        const {id, method, params, sessionId} = JSON.parse(data);
        if (method === "Target.attachToTarget") {
            assert.equal(sessionId, undefined);
            assert.equal(params.flatten, true);
            this.reply({id, result: {sessionId: `session-${params.targetId}`}});
        } else {
            this.reply({id, sessionId: "wrong-session", result: "unexpected"});
            this.reply({id, sessionId, result: method + ":" + sessionId});
        }
    }

    close() {}
}

async function testTabLifecycle() {
    const url = "http://127.0.0.1:1234/tab";
    const commands = [
        ["Target.createTarget", {url}, undefined, {targetId: "second"}],
        ["Target.attachToTarget", {targetId: "second", flatten: true}, undefined, {sessionId: "tab-session"}],
        ["Runtime.evaluate", /GOAL10-TAB-READY/, "tab-session", {result: {value: true}}],
        ["Target.activateTarget", {targetId: "second"}, undefined, {}],
        ["Runtime.evaluate", /!document\.hidden/, "tab-session", {result: {value: true}}],
        ["Target.activateTarget", {targetId: "original"}, undefined, {}],
        ["Runtime.evaluate", /!document\.hidden/, "original-session", {result: {value: true}}],
        ["Target.closeTarget", {targetId: "second"}, undefined, {success: true}],
        ["Target.getTargets", undefined, undefined, {targetInfos: [{targetId: "original"}]}],
    ];
    const browser = {async call(method, params, timeout, session) {
        const [expected, expectedParams, expectedSession, reply] = commands.shift();
        assert.equal(method, expected);
        if (expectedParams instanceof RegExp) assert.match(params.expression, expectedParams);
        else assert.deepEqual(params, expectedParams);
        assert.equal(session, expectedSession);
        return reply;
    }};
    const page = {call: (method, params, timeout) => browser.call(method, params, timeout, "original-session")};
    const records = [];
    await exerciseTabs(browser, page, "original", url, (...args) => records.push(args));
    assert.deepEqual(commands, []);
    assert.deepEqual(records, [["created-tab", {id: "second", url}]]);
}

(async () => {
    const browser = await connect("ws://127.0.0.1:9222/devtools/browser/test", "test", Socket);
    const [left, right] = await Promise.all([attachPage(browser, "left"), attachPage(browser, "right")]);
    const replies = await Promise.all([left.call("Runtime.evaluate"), right.call("Page.captureScreenshot")]);
    assert.deepEqual(replies, ["Runtime.evaluate:session-left", "Page.captureScreenshot:session-right"]);
    assert.equal(await browser.call("Browser.getVersion"), "Browser.getVersion:undefined");
    await assert.rejects(attachPage({call: async () => ({})}, "invalid"), /did not assign/);
    await assert.rejects(connect("ws://192.0.2.1/", "outside", Socket), /loopback/);
    browser.close();
    await testTabLifecycle();
})().catch(error => {console.error(error); process.exitCode = 1;});
