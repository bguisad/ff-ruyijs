"""Regression check for Engine GC heap parity, pending HTMLImageElement GC/inert
lifecycle, ExceptionCapture overflow root-cause preservation, and OOM-safe RPC framing (#55)."""
import base64
import json
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from ruyijs import Context, Engine, JSError
from ruyijs._context import process_environment, resolve_shell, start_shell
from ruyijs._pipe import Pipe

TINY_PNG = base64.b64decode(
    "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+jp1sAAAAASUVORK5CYII="
)

JS_ALLOC_LARGE = """
globalThis.keep = [];
for (let i = 0; i < 600000; i++) {
    keep.push({a: i, b: i + 1, c: i + 2, d: i + 3});
}
keep.length
"""

# Images that change document. ADOPTION runs at once, ADOPTION_LATER after the queued
# image tasks; a document without a browsing context loads nothing, and an image taken
# from one into the page loads there (HTMLImageElement::NodeInfoChanged).
ADOPTION = """
(() => {
  const events = window.__events = {}, later = window.__later = {}, held = window.__held = [];
  const load = (name, img, url = '/adopt/' + name + '.png') => {
    img.onload = () => (events[name] ||= []).push('load');
    img.onerror = () => (events[name] ||= []).push('error');
    img.src = url;
    return img;
  };
  const template = (html) => {
    const element = document.createElement('template');
    element.innerHTML = html;
    return element.content;
  };
  const page = document.body, item = template('<p><img></p>');
  const copy = (name, url) => {
    const content = item.cloneNode(true);
    held.push(load(name, content.querySelector('img'), url));
    return content;
  };
  load('before', new Image());
  page.append(copy('template-copy'));
  for (const name of ['copy-later', 'range-insert', 'range-surround']) later[name] = copy(name);
  later.absolute = copy('copy-absolute', location.origin + '/adopt/copy-absolute.png');
  later.stays = copy('template-stays');
  page.append(template('<img src="/adopt/template-parsed.png">'));
  const parsed = new DOMParser().parseFromString('<img>', 'text/html');
  page.append(load('dom-parser', parsed.images[0]));
  const other = document.implementation.createHTMLDocument('');
  document.adoptNode(load('created-document', other.createElement('img')));
  other.body.append(load('leaves-page', new Image()));
  // Nothing refers to this tree, and script never saw the image in it.
  document.createElement('div').append(template('<img src="/adopt/dropped-tree.png">'));
  load('after', new Image());
})();
"""
ADOPTION_LATER = """
(() => {
  const later = window.__later, range = document.createRange();
  document.body.append(later['copy-later'], later.absolute);
  range.selectNodeContents(document.body);
  range.insertNode(later['range-insert']);
  range.selectNodeContents(document.body.appendChild(document.createElement('b')));
  range.surroundContents(later['range-surround'].querySelector('img'));
})();
"""
# Recorded from Firefox 160 (headless, this page over HTTP); two runs agree.
FIREFOX_ADOPTION = {
    "events": {
        "after": ["load"], "before": ["load"], "copy-absolute": ["load"], "copy-later": ["load"],
        "created-document": ["load"], "dom-parser": ["load"], "leaves-page": ["error"],
        "range-insert": ["load"], "range-surround": ["load"], "template-copy": ["load"],
    },
    "requests": [
        "after", "before", "copy-absolute", "copy-later", "created-document", "dom-parser", "dropped-tree",
        "range-insert", "range-surround", "template-copy", "template-parsed",
    ],
}


def _start_server():
    hits = []

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_GET(self):
            hits.append(self.path)
            self.send_response(200)
            self.send_header("Content-Type", "image/png")
            self.send_header("Content-Length", str(len(TINY_PNG)))
            self.end_headers()
            self.wfile.write(TINY_PNG)

    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server, f"http://127.0.0.1:{server.server_port}", hits


def _advance_until(ctx, done, timeout=15.0):
    """Drive the page until done(): a context's first request also waits for its HTTP helper to start."""
    deadline = time.monotonic() + timeout
    while not done() and time.monotonic() < deadline:
        ctx.advance(50)


def _rpc_call(pipe, req_id, op, timeout=20.0, **fields):
    payload = json.dumps({"id": req_id, "op": op, **fields}, ensure_ascii=True).encode("utf-8")
    deadline = time.monotonic() + timeout
    pipe.send(payload, deadline)
    return json.loads(pipe.receive(deadline).decode("utf-8"))


def main():
    server, base, hits = _start_server()
    try:
        # 1. Unreferenced (new Image()).src survives GC + ReclaimPending without NotFoundError
        with Context(timeout=20) as ctx:
            ctx.load_page(f"{base}/", "<!doctype html><div id='__nuxt'><img src='/ssr.png'></div>")
            hits.clear()
            ctx.eval("""
                window.__pixelLoaded = false;
                document.getElementById('__nuxt').innerHTML = '<span>hydrated</span>';
                (() => {
                    const img = new Image();
                    img.onload = () => { window.__pixelLoaded = true; };
                    img.src = '/pixel.gif';
                })();
            """)
            ctx.collect_garbage()
            ctx.eval("document.createElement('div')")
            _advance_until(ctx, lambda: ctx.eval("window.__pixelLoaded"))
            assert "/pixel.gif" in hits, f"unreferenced pixel dropped: {hits}"
            assert ctx.eval("window.__pixelLoaded") is True, "onload did not fire on rooted Image"
        print("ok   unreferenced (new Image()).src survives GC, fetches pixel, fires onload")

        # 2. Inert documents (<template>, createHTMLDocument) skip image fetch; bad URL fires onerror
        hits.clear()
        with Context(timeout=20) as ctx:
            ctx.load_page(
                f"{base}/",
                f"<!doctype html><template id='t'><img src='{base}/in-template.png'></template>",
            )
            ctx.eval(f"""
                window.__badImgErr = false;
                document.getElementById('t').content.firstChild.setAttribute('src', '{base}/in-template2.png');
                const inertImg = document.implementation.createHTMLDocument('inert').createElement('img');
                inertImg.src = '{base}/in-inert-doc.png';
                const bad = new Image();
                bad.onerror = () => {{ window.__badImgErr = true; }};
                bad.src = 'http://[::1';
                window.__control = new Image();
                window.__control.src = '{base}/control.png';
            """)
            # The page's own image, queued last, shows that requests had time to go out.
            _advance_until(ctx, lambda: ctx.eval("window.__control.naturalWidth > 0"))
            ctx.advance(300)
            assert hits == ["/control.png"], f"inert document unexpectedly fetched images: {hits}"
            assert ctx.eval("window.__badImgErr") is True, "invalid URL did not fire onerror"
        print("ok   inert <template>/createHTMLDocument skip image fetch; invalid URL fires onerror")

        # 3. Cross-document adoptNode with pending image src remaps cleanly
        hits.clear()
        with Context(timeout=20) as ctx:
            ctx.load_page(f"{base}/", "<!doctype html><iframe id='f'></iframe>")
            ctx.eval("""
                window.__adoptedLoaded = false;
                const fdoc = document.getElementById('f').contentDocument;
                const img = fdoc.createElement('img');
                img.src = '/adopted.png';
                const adopted = document.adoptNode(img);
                adopted.onload = () => { window.__adoptedLoaded = true; };
                document.body.appendChild(adopted);
            """)
            ctx.collect_garbage()
            ctx.eval("document.createElement('span')")
            _advance_until(ctx, lambda: ctx.eval("window.__adoptedLoaded"))
            assert "/adopted.png" in hits, f"adopted image not fetched: {hits}"
            assert ctx.eval("window.__adoptedLoaded") is True, "adopted image onload did not fire"
        print("ok   cross-document adoptNode remaps pending image cleanly")

        # 3b. The same images load, and the same ones do not, as in Firefox 160
        hits.clear()
        with Context(timeout=20) as ctx:
            ctx.load_page(f"{base}/", "<!doctype html><body></body>")
            # Held by script (window.__held): a collection still drops the listeners of a node
            # that only its detached tree refers to, a gap of its own.
            count = "Object.keys(window.__events).length"
            for script, loads in ((ADOPTION, 6), (ADOPTION_LATER, len(FIREFOX_ADOPTION["events"]))):
                ctx.eval(script + "0")
                ctx.collect_garbage()
                ctx.eval("document.createElement('div')")
                _advance_until(ctx, lambda: ctx.eval(count) >= loads)
            ctx.advance(300)
            events = json.loads(ctx.eval("JSON.stringify(window.__events)"))
        got = {"events": events, "requests": sorted(path.split("/")[-1][:-4] for path in hits)}
        assert got == FIREFOX_ADOPTION, f"adopted images: got {got}, Firefox 160 {FIREFOX_ADOPTION}"
        print("ok   images adopted from template, DOMParser and created documents load as in Firefox")

        # 3c. The image task belongs to the image's document, not to the realm whose setter queued it:
        # it goes with a removed frame. It used to run on the frame's freed document model.
        with Context(timeout=20) as ctx:
            ctx.load_page(f"{base}/", "<!doctype html><iframe id='f'></iframe>")
            ctx.drain_timers()
            ctx.eval("""
                (() => {
                  const frame = document.getElementById('f');
                  const img = frame.contentDocument.createElement('img');
                  Element.prototype.setAttribute.call(img, 'src', '/removed-frame.png');
                  frame.remove();
                })();
            """)
            executed = ctx.drain_timers()["executed"]
            assert executed == 0, f"{executed} image task(s) ran for a removed frame"
        print("ok   a removed frame takes its queued image task with it")

        # 4. Engine session matches standalone Context 4 GiB GC heap cap (no 32 MiB OOM)
        with Context(timeout=30) as ctx:
            assert ctx.eval(JS_ALLOC_LARGE) == 600000
        with Engine(timeout=30) as engine:
            with engine.context(timeout=30) as ctx:
                assert ctx.eval(JS_ALLOC_LARGE) == 600000
                assert ctx.eval("1 + 1") == 2
        print("ok   Engine session allocates 600k live objects (>38 MiB) without 32 MiB OOM")

        # 5. ExceptionCapture overflow preserves first exception + stack across >64 errors
        with Context(timeout=20) as ctx:
            ctx.load_page("https://example.com/", "<!doctype html><body></body>")
            ctx.eval("""
                setTimeout(() => { throw new TypeError('FIRST_TIMER_ROOT'); }, 1);
                for (let t = 0; t < 70; t++) {
                    setTimeout(() => { throw new Error('noise-' + t); }, 1);
                }
            """)
            caught = None
            try:
                ctx.advance(20)
            except JSError as exc:
                caught = exc
            assert caught is not None and caught.name == "TypeError"
            assert "FIRST_TIMER_ROOT" in caught.message and caught.stack, (caught.name, caught.message, caught.stack)

            caught_rej = None
            try:
                ctx.eval("""
                    Promise.reject(new ReferenceError('FIRST_REJECTION_ROOT'));
                    for (let i = 0; i < 70; i++) Promise.reject('noise-' + i);
                    1
                """)
            except JSError as exc:
                caught_rej = exc
            assert caught_rej is not None and caught_rej.name == "ReferenceError"
            assert "FIRST_REJECTION_ROOT" in caught_rej.message, (caught_rej.name, caught_rej.message)
        print("ok   ExceptionCapture overflow preserves first timer & promise rejection root causes")

        # 6. Hard 16 MiB OOM preserves exact RPC ids, never EOFs, and supports collect + close
        shell = resolve_shell(None)
        pipe, stderr = Pipe(), tempfile.TemporaryFile()
        proc = start_shell(
            shell, ["--gc-param=maxBytes=16777216", "--ruyijs-rpc", pipe.name, "--ruyijs-mode", "default"],
            process_environment(shell), stderr,
        )
        try:
            pipe.connect(time.monotonic() + 15.0)
            r1 = _rpc_call(
                pipe, 1, "eval",
                code="globalThis.oom=[]; for (let i=0;i<500000;i++) oom.push({a:i,b:i+1,c:i+2,d:i+3}); oom.length",
            )
            assert r1.get("id") == 1 and r1.get("ok") is False and "out of memory" in r1["error"]["message"].lower(), r1
            r2 = _rpc_call(pipe, 99, "eval", code="({id: 777}).id + 1")
            assert r2.get("id") == 99 and isinstance(r2.get("ok"), bool), r2
            r3 = _rpc_call(pipe, 100, "collect")
            assert r3.get("id") == 100 and r3.get("ok") is True, r3
            r4 = _rpc_call(pipe, 101, "close")
            assert r4.get("id") == 101 and r4.get("ok") is True, r4
        finally:
            pipe.close()
            try:
                proc.wait(timeout=5)
            except Exception:
                proc.kill()
            stderr.close()
        print("ok   hard 16 MiB OOM preserves exact RPC ids, never EOFs, and handles collect + close")
    finally:
        server.shutdown()
        server.server_close()


if __name__ == "__main__":
    main()
    sys.exit(0)
