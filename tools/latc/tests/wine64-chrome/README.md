# Wine64 Chrome interaction fixtures

These assets test a graphical Windows Chrome page through Wine, not headless
Chrome. They do not launch Wine, select an AOT cache, disable GPU/sandbox features,
or close the browser. The enclosing runner must record those checks and perform
normal window-manager close, residual-process and Crashpad checks.

## Assets

- `fixture-server.py`: loopback HTTP server, deterministic input page, second tab,
  and 90112-byte download. It prints its ephemeral port, JavaScript readiness,
  and input/tab/download proof requests to stdout.
- `actions.js`: Node.js 24 action driver. CDP observes the page and manages
  navigation, tabs and the download destination. Mouse and keyboard input use
  XTest only. No DOM input/click or CDP input-event fallback is provided.
- `xtest-input.c`: native X11/XInput/XTest helper for focus, root-screen mouse
  coordinates and the test keyboard token.
- `check-window.py`: requires the page's adjacent color markers in a native
  X11 screen capture, across at least eight scanlines. A title, DOM state,
  DevTools screenshot or nonblack toolbar alone does not pass this gate.
- `verify-execution.py`: joins sampled PE entry/return records to the image's
  guest mappings, the published module's executable host mappings, process
  roles, and action byte-offset boundaries. Lookup-only records, a wrong
  module, missing returns or GPU background activity alone do not pass.
- `summarize-jit.py`: aggregates generated JIT publications by namespace PID
  and remaining PE keys by source SHA, RVA and flags. It does not count AOT
  dispatch misses or prove that all process stderr streams were captured.

The action driver waits for animation frames and first contentful paint before
input, checks native screen pixels, and uses the marker to translate DOM target
coordinates into root-screen coordinates. Both trusted mousedown and trusted
click must arrive on the selected element. Each retry is recorded. It verifies
the typed value, result text, navigation, second-tab visibility, return to the
first tab, tab closure, and download size/SHA256.

Restore-pages dialogs are closed with native `WM_DELETE_WINDOW` requests, like
the enclosing runner's normal browser close. The driver
waits for their visible windows to disappear, including recreated windows,
before refocusing the page. A dialog that remains visible fails the run; it
does not bypass the native-screen marker gate.

## Run

Run fixture self-tests with:

```sh
make -C tools/latc test-wine64-chrome-fixtures
```

Build the native input helper outside the source tree, in the task's `~/tmp`
evidence directory:

```sh
cc -Wall -Wextra -Werror -O2 tools/latc/tests/wine64-chrome/xtest-input.c \
  -o "$EVIDENCE/xtest-input" -lX11 -lXi -lXtst
```

Start the fixture server in the browser's network namespace. In the same X11
environment as Chrome, run `node tools/latc/tests/wine64-chrome/actions.js` with:

- `CHROME_ACTION_RUN`: fresh evidence directory, with no existing `downloads/`.
- `CHROME_ACTION_PROFILE`: persistent profile containing `DevToolsActivePort`.
- `CHROME_XTEST_INPUT`: absolute path to the compiled native input helper.
- `CHROME_XWD`: optional absolute path to an XWD-compatible root/window capture helper.

The runner must enable loopback remote debugging and start on the local fixture
page. Repeat with the same profile/cache to verify restart; do not create a fresh
profile for the repeat. A successful action driver is not full AOT acceptance:
prove actual PE execution, classify ELF/PE/anonymous fallback, retain build and
cache identities, verify the network sandbox after the actions, and verify
normal shutdown and absence of crashes. GPU-specific checks are separate and
are only applicable to GPU acceptance runs.

For sampled native execution evidence, set `CHROME_PE_EXECUTION_LOG` to the
runner's stderr path. The action driver records byte offsets in
`execution-phases.jsonl`. Run the verifier with `RUN IMAGE MODULE` after the
enclosing runner captures `post-action-state/live-state/`. The runner's
existing `LATC_TRACE_TB_PC`/`LATC_TRACE_TB_MASK` options supply paired execution
records; choose a bounded sample and retain source/module identities. This
observation is supplemental to normal repeated functional runs, not a substitute.

For JIT diagnostics, set `LATX_AOT_V2_TRACE_JIT_GENERATED=1` for the runner and
its exec descendants. Run `python3 summarize-jit.py RUN/guest.stderr` on the
combined trace. It distinguishes mapped ELF, mapped PE, executable anonymous
pages and unclassified origins. Check process inventories against the trace;
missing evidence and unclassified origins must not be treated as zero fallback.
