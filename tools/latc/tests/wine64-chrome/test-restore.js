"use strict";
const assert = require("node:assert/strict");
const {dismissRestore} = require("./actions.js");

async function scenario(windows, closes, fail = false) {
    const keys = [], focused = [], evidence = [];
    let active = windows;
    const runTool = (command, args) => {
        if (command === "xwininfo") {
            if (args[0] === "-root") return active.map(id => `${id} "Restore pages?"`).join("\n");
            return "Map State: IsViewable";
        }
        if (args[0] === "focus") focused.push(args[1]);
        if (args[0] === "close") {
            keys.push(args[1]);
            if (closes) active = active.slice(1);
        }
    };
    const action = dismissRestore("0xmain", {runTool, pause: async () => {},
        save: (name, rows) => evidence.push({name, rows: [...rows]})});
    if (fail) await assert.rejects(action, /remained visible/);
    else await action;
    return {keys, focused, evidence};
}

(async () => {
    const absent = await scenario([], true);
    assert.deepEqual(absent.keys, []);
    assert.deepEqual(absent.focused, ["0xmain"]);
    const rebuilt = await scenario(["0xabc", "0xdef"], true);
    assert.deepEqual(rebuilt.keys, ["0xabc", "0xdef"]);
    assert.deepEqual(rebuilt.focused, ["0xmain"]);
    assert.equal(rebuilt.evidence.at(-1).rows.length, 2);
    const stuck = await scenario(["0xaaa"], false, true);
    assert.equal(stuck.keys.length, 20);
    assert.ok(!stuck.focused.includes("0xmain"));
    for (const state of ["unmapped", "destroyed"]) {
        const keys = [];
        await dismissRestore("0xmain", {
            runTool: (command, args) => {
                if (command !== "xwininfo") { keys.push(args[0]); return; }
                if (args[0] === "-root") return '0xaaa "Restore pages?"';
                if (state === "unmapped") return "Map State: IsUnMapped";
                throw Object.assign(new Error("window destroyed"), {stderr: "BadWindow"});
            }, pause: async () => {}, save: () => {}
        });
        assert.deepEqual(keys, ["focus"]);
    }
    await assert.rejects(dismissRestore("0xmain", {
        runTool: (command, args) => {
            if (args[0] === "-root") return '0xaaa "Restore pages?"';
            throw Object.assign(new Error("X11 disconnected"), {stderr: "connection lost"});
        }, pause: async () => {}, save: () => {}
    }), /X11 disconnected/);
    console.log("restore dismissal: absent, rebuilt, stuck, unmapped, destroyed and X11-error states pass");
})().catch(error => { console.error(error); process.exitCode = 1; });
