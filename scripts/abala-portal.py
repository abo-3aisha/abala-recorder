#!/usr/bin/env python3
"""Wayland ScreenCast portal -> PipeWire -> raw BGRx stdout for abala-capture.

Usage: abala-portal.py WIDTH HEIGHT FPS
Writes ONLY raw BGRx frames to stdout (fd 1); all logs/errors go to stderr.

Uses xdg-desktop-portal's org.freedesktop.portal.ScreenCast API:
  CreateSession -> SelectSources -> Start -> OpenPipeWireRemote
Then streams the PipeWire node through GStreamer (pipewiresrc) scaled/rate-
adjusted to exactly WIDTHxHEIGHT @ FPS BGRx.

Stops cleanly on SIGINT/SIGTERM/SIGHUP, parent death, PipeWire errors, or when the
user clicks "Stop sharing" in the desktop's system indicator (portal Session
Closed signal).
"""

import ctypes
import os
import secrets
import signal
import sys

import gi

gi.require_version("Gst", "1.0")
from gi.repository import Gio, GLib, Gst  # noqa: E402

PR_SET_PDEATHSIG = 1
SIGKILL = 9


def log(msg):
    sys.stderr.write(f"abala-portal: {msg}\n")
    sys.stderr.flush()


def main():
    orig_ppid = os.getppid()
    try:
        libc = ctypes.CDLL("libc.so.6", use_errno=True)
        libc.prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0)
    except Exception as exc:
        log(f"prctl warning: {exc}")
    if os.getppid() != orig_ppid:
        os._exit(1)

    if len(sys.argv) < 4:
        log("usage: abala-portal.py WIDTH HEIGHT FPS")
        return 2
    w = max(16, min(8192, int(sys.argv[1]))) & ~1
    h = max(16, min(8192, int(sys.argv[2]))) & ~1
    fps = max(1, min(240, int(sys.argv[3])))

    Gst.init(None)
    bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
    desktop = "org.freedesktop.portal.Desktop"
    obj_path = "/org/freedesktop/portal/desktop"
    sc_iface = "org.freedesktop.portal.ScreenCast"
    req_iface = "org.freedesktop.portal.Request"

    loop = GLib.MainLoop()
    sender = bus.get_unique_name() or ":1.0"
    if sender.startswith(":"):
        sender = sender[1:]
    sender = sender.replace(".", "_")

    def call_request(iface, method, extra_args):
        token = "abala_" + secrets.token_hex(8)
        req_path = f"/org/freedesktop/portal/desktop/request/{sender}/{token}"
        state = {"done": False, "code": 2, "results": {}}

        def on_resp(_bus, _sender, _path, _iface, _sig, params, _data):
            code, results = params.unpack()
            state["code"] = code
            state["results"] = results
            state["done"] = True
            loop.quit()

        sid = bus.signal_subscribe(
            None,  # sender: any (request path contains our unguessable token)
            req_iface,
            "Response",
            req_path,
            None,
            Gio.DBusSignalFlags.NONE,
            on_resp,
            None,
        )
        try:
            opts = dict(extra_args[-1])
            opts["handle_token"] = GLib.Variant("s", token)
            if method == "CreateSession":
                args = GLib.Variant("(a{sv})", (opts,))
            elif method == "SelectSources":
                args = GLib.Variant("(oa{sv})", (extra_args[0], opts))
            elif method == "Start":
                args = GLib.Variant("(osa{sv})", (extra_args[0], extra_args[1], opts))
            else:
                raise RuntimeError(f"unhandled portal method {method}")
            bus.call_sync(
                desktop,
                obj_path,
                iface,
                method,
                args,
                None,
                Gio.DBusCallFlags.NONE,
                120000,
                None,
            )
            while not state["done"]:
                loop.run()
            if state["code"] != 0:
                raise RuntimeError(f"{method} denied/cancelled (code {state['code']})")
            return state["results"]
        finally:
            bus.signal_unsubscribe(sid)

    # 1. CreateSession
    res = call_request(sc_iface, "CreateSession", [{}])
    session_handle = res.get("session_handle")
    if session_handle is None:
        raise RuntimeError("portal CreateSession returned no session_handle")
    if isinstance(session_handle, GLib.Variant):
        session_handle = session_handle.get_string()
    log(f"session created: {session_handle}")

    # Persist permission token for this login session so pause/resume segments
    # (which start fresh abala-portal.py processes) reuse the chosen monitor
    # without popping the system picker on every resume.
    rdir = os.environ.get("XDG_RUNTIME_DIR") or f"/tmp"
    token_file = os.path.join(rdir, f"abala-portal-restore-{os.getuid()}")
    saved_token = None
    try:
        with open(token_file, "r", encoding="utf-8") as tf:
            saved_token = tf.read().strip() or None
    except OSError:
        pass

    for attempt in (0, 1):
        sel_opts = {
            "types": GLib.Variant("u", 1),
            "multiple": GLib.Variant("b", False),
            "cursor_mode": GLib.Variant("u", 2),
            "persist_mode": GLib.Variant("u", 2),
        }
        if saved_token:
            sel_opts["restore_token"] = GLib.Variant("s", saved_token)
        try:
            call_request(sc_iface, "SelectSources", [session_handle, sel_opts])
            # 3. Start (shows compositor's screen picker unless restore_token applies)
            start_res = call_request(sc_iface, "Start", [session_handle, ""])
            break
        except Exception as exc:
            if saved_token and attempt == 0:
                log(f"saved portal token unusable ({exc}); prompting once")
                saved_token = None
                try:
                    os.unlink(token_file)
                except OSError:
                    pass
                continue
            raise

    new_token = start_res.get("restore_token")
    if isinstance(new_token, GLib.Variant):
        new_token = new_token.get_string()
    if new_token:
        try:
            fd = os.open(token_file, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
            with os.fdopen(fd, "w", encoding="utf-8") as tf:
                tf.write(str(new_token))
        except OSError as exc:
            log(f"could not cache portal token: {exc}")

    streams = start_res.get("streams")
    if isinstance(streams, GLib.Variant):
        streams = streams.unpack()
    if streams is None or len(streams) == 0:
        raise RuntimeError("portal Start returned no streams")
    node_id = int(streams[0][0])
    log(f"selected PipeWire node {node_id}")

    # 4. OpenPipeWireRemote
    (_reply, fd_list) = bus.call_with_unix_fd_list_sync(
        desktop,
        obj_path,
        sc_iface,
        "OpenPipeWireRemote",
        GLib.Variant("(oa{sv})", (session_handle, {})),
        GLib.VariantType("(h)"),
        Gio.DBusCallFlags.NONE,
        30000,
        None,
        None,
    )
    pw_fd = os.dup(fd_list.get(0))
    log(f"opened PipeWire remote fd={pw_fd}")

    pipeline_desc = (
        f"pipewiresrc fd={pw_fd} path={node_id} do-timestamp=true "
        "! queue leaky=downstream max-size-buffers=4 "
        "! videoconvert ! videoscale ! videorate "
        f"! video/x-raw,format=BGRx,width={w},height={h},framerate={fps}/1,pixel-aspect-ratio=1/1 "
        "! fdsink fd=1"
    )
    log("pipeline: " + pipeline_desc)
    pipeline = Gst.parse_launch(pipeline_desc)

    def on_gst_msg(_bus, msg):
        t = msg.type
        if t == Gst.MessageType.ERROR:
            err, dbg = msg.parse_error()
            log(f"GStreamer error: {err.message} ({dbg})")
            loop.quit()
        elif t == Gst.MessageType.EOS:
            log("GStreamer EOS")
            loop.quit()
        return True

    pipeline.get_bus().add_watch(GLib.PRIORITY_DEFAULT, on_gst_msg, None)

    closed_sid = bus.signal_subscribe(
        None,
        "org.freedesktop.portal.Session",
        "Closed",
        session_handle,
        None,
        Gio.DBusSignalFlags.NONE,
        lambda *_a: loop.quit(),
        None,
    )

    def stop_clean(*_args):
        loop.quit()
        return False

    for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, sig, stop_clean)

    # Restore default SIGPIPE in child so closed stdout kills us cleanly on write.
    signal.signal(signal.SIGPIPE, signal.SIG_DFL)

    pipeline.set_state(Gst.State.PLAYING)
    try:
        loop.run()
    finally:
        pipeline.set_state(Gst.State.NULL)
        try:
            bus.signal_unsubscribe(closed_sid)
        except Exception:
            pass
        try:
            os.close(pw_fd)
        except OSError:
            pass
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as exc:
        log(f"fatal: {exc}")
        sys.exit(1)
