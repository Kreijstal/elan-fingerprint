#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 elan-fingerprint contributors
#
"""Guided fingerprint data collector for debugging libfprint/fprintd on ELAN
swipe sensors (04f3:0c4f).

It walks you through these phases and records everything needed to work out
why enrollment/verification fails:

  1. CAPTURE : N plain swipes -> stitched image, minutiae count, raw frames
  2. ENROLL  : a real fp_device_enroll (the exact path fprintd uses), logging
               every stage result / retry reason
  3. VERIFY  : N verifies against that enrollment (same finger)
  4. IMPOSTOR: M verifies with a different finger (false-accept check)

Output goes to a timestamped session directory (created in the CWD):
  session.jsonl   one JSON event per swipe/stage/verify (machine readable)
  summary.txt     human readable summary
  libfprint.log   full G_MESSAGES_DEBUG=all libfprint log (stderr)
  frames/         raw background-subtracted frames  sNNN-fNNNN-WxH.u16
  images/         stitched swipe images (PGM)

Run (it re-execs itself under sudo for raw USB access):
  cd <repo>/build
  python3 ../tools/elan_collect.py [--captures 6] [--verifies 6] [--impostor 3]
"""
import argparse
import json
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
BUILD = os.path.join(os.path.dirname(HERE), "build")
PASS_ENV = ("ELAN_COLLECT_CHILD", "G_MESSAGES_DEBUG", "GI_TYPELIB_PATH",
            "LD_LIBRARY_PATH", "ELAN_DUMP_DIR", "ELAN_SESSION")


def reexec_env():
    """Re-exec once with the env libfprint needs (before GLib/gi import)."""
    if os.environ.get("ELAN_COLLECT_CHILD"):
        return
    sess = os.path.abspath("elan-session-" + time.strftime("%Y%m%d-%H%M%S"))
    os.makedirs(os.path.join(sess, "frames"), exist_ok=True)
    os.makedirs(os.path.join(sess, "images"), exist_ok=True)
    # session dir must be writable by root-run process (it is) and readable by us
    os.chmod(sess, 0o777)
    for sub in ("frames", "images"):
        os.chmod(os.path.join(sess, sub), 0o777)
    env = dict(os.environ)
    env.update({
        "ELAN_COLLECT_CHILD": "1",
        "G_MESSAGES_DEBUG": "all",
        "GI_TYPELIB_PATH": os.path.join(BUILD, "libfprint"),
        "LD_LIBRARY_PATH": os.path.join(BUILD, "libfprint") + ":" + env.get("LD_LIBRARY_PATH", ""),
        "ELAN_DUMP_DIR": os.path.join(sess, "frames"),
        "ELAN_SESSION": sess,
    })
    env.pop("ELAN_VIEWER", None)  # the viewer hack drops frames; never use here
    argv = [sys.executable] + sys.argv
    if os.geteuid() != 0:
        print("Raw USB access needs root; re-running with sudo...")
        keep = PASS_ENV + tuple(k for k in ("DISPLAY", "XAUTHORITY") if k in env)
        os.execvp("sudo", ["sudo", "env"] + [f"{k}={env[k]}" for k in keep] + argv)
    os.execvpe(sys.executable, argv, env)


reexec_env()

# send libfprint's debug output (stderr) to the session log
SESS = os.environ["ELAN_SESSION"]
os.dup2(os.open(os.path.join(SESS, "libfprint.log"),
                os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o666), 2)

import gi  # noqa: E402

gi.require_version("FPrint", "2.0")
from gi.repository import FPrint, Gio, GLib  # noqa: E402

EVENTS = open(os.path.join(SESS, "session.jsonl"), "a", buffering=1)
SUMMARY = []  # (phase, label, outcome)
RETRY_NAMES = ("GENERAL", "TOO_SHORT", "CENTER_FINGER", "REMOVE_FINGER", "TOO_FAST")


def ev(**kw):
    kw["t"] = round(time.time(), 3)
    EVENTS.write(json.dumps(kw) + "\n")


def say(msg=""):
    sys.stdout.write(msg + "\n")
    sys.stdout.flush()


AUTO = "--auto" in sys.argv
NOPOPUP = "--no-popup" in sys.argv
# The collector runs as root (raw USB access); popups/sounds must go to the
# desktop user who invoked sudo.
import pwd  # noqa: E402

GUI_USER = os.environ.get("SUDO_USER") or pwd.getpwuid(os.getuid()).pw_name
_gui_pw = pwd.getpwnam(GUI_USER)
GUI_ENV = ["DISPLAY=" + os.environ.get("DISPLAY", ":0"),
           "XAUTHORITY=" + os.environ.get("XAUTHORITY", os.path.join(_gui_pw.pw_dir, ".Xauthority")),
           "XDG_RUNTIME_DIR=/run/user/%d" % _gui_pw.pw_uid]
SOUND = "/usr/share/sounds/freedesktop/stereo/%s.oga"


def alert(text, sound="message", secs=4):
    """Pop a zenity window on the X11 display + play a sound (non-blocking)."""
    if NOPOPUP:
        return
    import subprocess
    base = ["runuser", "-u", GUI_USER, "--", "env"] + GUI_ENV
    try:
        subprocess.Popen(base + ["zenity", "--info", "--no-wrap", "--title=ELAN fingerprint",
                                 "--timeout=%d" % secs, "--text=<span size='xx-large'><b>%s</b></span>" % text],
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        subprocess.Popen(base + ["paplay", SOUND % sound],
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    except OSError:
        pass


def ask(msg):
    ev(phase="prompt", text=msg.strip(), auto=AUTO)
    sys.stdout.write(msg)
    sys.stdout.flush()
    if AUTO:
        sys.stdout.write("(auto)\n")
        alert(msg.strip().split("]")[0].lstrip("[\n") + "  >>  SWIPE NOW", "bell", 6)
        time.sleep(3)  # let the previous finger lift / user get ready
        return ""
    try:
        return input()
    except EOFError:
        sys.exit(1)


def describe_error(err):
    for n in RETRY_NAMES:
        if err.matches(FPrint.DeviceRetry.quark(), getattr(FPrint.DeviceRetry, n)):
            return "RETRY_" + n
    return f"ERROR:{err.domain}:{err.code}:{err.message}"


def with_timeout(seconds):
    c = Gio.Cancellable()
    GLib.timeout_add_seconds(seconds, lambda: (c.cancel(), False)[1])
    return c


def latest_swipe_frames():
    """(swipe number, frame count) of the newest swipe the driver dumped."""
    names = sorted(os.listdir(os.path.join(SESS, "frames")))
    if not names:
        return 0, 0
    last = names[-1].split("-")[0]
    return int(last[1:]), sum(1 for n in names if n.startswith(last + "-"))


def minutiae_count(img):
    state = {}

    def cb(src, res, _data):
        try:
            src.detect_minutiae_finish(res)
            state["ok"] = True
        except GLib.Error as e:
            state["err"] = str(e)

    img.detect_minutiae(None, cb, None)
    ctx, t0 = GLib.MainContext.default(), time.time()
    while not state and time.time() - t0 < 20:
        ctx.iteration(False)
        time.sleep(0.005)
    return len(img.get_minutiae()) if state.get("ok") else -1


def save_pgm(img, path):
    w, h = img.get_width(), img.get_height()
    with open(path, "wb") as f:
        f.write(b"P5\n%d %d\n255\n" % (w, h))
        f.write(bytes(img.get_data())[: w * h])


def phase_capture(dev, n):
    say(f"\n=== PHASE 1: CAPTURE ({n} swipes) ===")
    say("Pull ONE finger smoothly across the sensor each time, at a medium,")
    say("steady speed. Same finger, same motion, every time.")
    for i in range(1, n + 1):
        ask(f"\n[capture {i}/{n}] Press Enter, then SWIPE your finger... ")
        t0 = time.time()
        try:
            img = dev.capture_sync(True, with_timeout(25))
        except GLib.Error as e:
            out = describe_error(e)
            say(f"   -> {out}")
            ev(phase="capture", i=i, outcome=out, secs=round(time.time() - t0, 2))
            SUMMARY.append(("capture", i, out))
            continue
        sw, nf = latest_swipe_frames()
        path = os.path.join(SESS, "images", f"capture-{i:02d}.pgm")
        save_pgm(img, path)
        mc = minutiae_count(img)
        out = f"ok {img.get_width()}x{img.get_height()} frames={nf} minutiae={mc}"
        say(f"   -> {out}")
        ev(phase="capture", i=i, outcome="ok", w=img.get_width(), h=img.get_height(),
           frames=nf, swipe=sw, minutiae=mc, secs=round(time.time() - t0, 2), image=path)
        SUMMARY.append(("capture", i, out))


def phase_enroll(dev, finger):
    say("\n=== PHASE 2: ENROLL (same code path fprintd uses) ===")
    say("Swipe repeatedly as prompted until it reports success.")
    ask("Press Enter, then swipe when ready... ")
    template = FPrint.Print.new(dev)
    template.set_finger(finger)
    total = dev.get_nr_enroll_stages()
    step = {"n": 0}

    def progress(device, completed, print_, data, error):
        step["n"] += 1
        sw, nf = latest_swipe_frames()
        out = describe_error(error) if error is not None else "stage_ok"
        if AUTO:
            alert(f"stage {completed}/{total}: {out}  >>  SWIPE AGAIN" if completed < total else "enroll done",
                  "message" if error is None else "dialog-warning", 5)
        say(f"   stage {completed}/{total}: {out}  -- "
            + ("swipe again" if completed < total else "done"))
        ev(phase="enroll", step=step["n"], completed=completed, outcome=out, swipe=sw, frames=nf)
        SUMMARY.append(("enroll", step["n"], f"{out} completed={completed}/{total} frames={nf}"))

    t0 = time.time()
    try:
        enrolled = dev.enroll_sync(template, with_timeout(180), progress, None)
    except GLib.Error as e:
        out = describe_error(e)
        say(f"   ENROLL FAILED: {out}")
        ev(phase="enroll", outcome="FAILED:" + out, secs=round(time.time() - t0, 2))
        SUMMARY.append(("enroll", "final", "FAILED " + out))
        return None
    say("   ENROLL SUCCEEDED")
    ev(phase="enroll", outcome="ok", secs=round(time.time() - t0, 2))
    SUMMARY.append(("enroll", "final", "ok"))
    return enrolled


def phase_verify(dev, enrolled, n, label):
    if n <= 0:
        return
    if label == "genuine":
        say(f"\n=== PHASE 3: VERIFY with the SAME finger ({n} tries) ===")
    else:
        say(f"\n=== PHASE 4: IMPOSTOR, use a DIFFERENT finger ({n} tries) ===")
    for i in range(1, n + 1):
        ask(f"\n[{label} {i}/{n}] Press Enter, then SWIPE... ")
        t0, retries = time.time(), []

        def match_cb(device, match, print_, data, error):
            if error is not None:
                retries.append(describe_error(error))

        try:
            matched, _p = dev.verify_sync(enrolled, with_timeout(30), match_cb, None)
            out = "MATCH" if matched else "NO_MATCH"
        except GLib.Error as e:
            out = describe_error(e)
        sw, nf = latest_swipe_frames()
        say(f"   -> {out}" + (f" (retries: {retries})" if retries else ""))
        ev(phase="verify", kind=label, i=i, outcome=out, retries=retries,
           swipe=sw, frames=nf, secs=round(time.time() - t0, 2))
        SUMMARY.append((f"verify-{label}", i, out))


def write_summary():
    lines = [f"Session: {SESS}", ""]
    lines += [f"{p:16} {l!s:6} {o}" for p, l, o in SUMMARY]
    gen = [o for p, _, o in SUMMARY if p == "verify-genuine"]
    imp = [o for p, _, o in SUMMARY if p == "verify-impostor"]
    if gen:
        lines.append(f"\nGenuine accepts : {sum(o == 'MATCH' for o in gen)}/{len(gen)}")
    if imp:
        lines.append(f"Impostor accepts: {sum(o == 'MATCH' for o in imp)}/{len(imp)}")
    text = "\n".join(lines)
    with open(os.path.join(SESS, "summary.txt"), "w") as f:
        f.write(text + "\n")
    say("\n" + text)
    say(f"\nAll data saved in: {SESS}")
    say("Give Claude that path and it will analyse the session.")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--captures", type=int, default=6)
    ap.add_argument("--verifies", type=int, default=6)
    ap.add_argument("--impostor", type=int, default=3)
    ap.add_argument("--finger", default="RIGHT_INDEX",
                    help="FPrint.Finger name, e.g. LEFT_THUMB, RIGHT_INDEX")
    ap.add_argument("--skip-enroll", action="store_true")
    ap.add_argument("--no-popup", action="store_true", help="no zenity popups (GUI handles prompts)")
    ap.add_argument("--auto", action="store_true",
                    help="no Enter prompts; X11 popup + sound tell you when to swipe")
    args = ap.parse_args()

    ctx = FPrint.Context()  # must stay referenced or libusb is torn down
    devs = ctx.get_devices()
    if not devs:
        say("No fingerprint device found by libfprint (unsupported or not plugged in).")
        sys.exit(1)
    dev = devs[0]
    say(f"Device: {dev.get_name()} (driver {dev.get_driver()}), "
        f"enroll stages: {dev.get_nr_enroll_stages()}, scan type: {dev.get_scan_type().value_nick}")
    ev(phase="init", device=dev.get_name(), driver=dev.get_driver(),
       stages=dev.get_nr_enroll_stages())
    ev(phase="plan", captures=args.captures, stages=dev.get_nr_enroll_stages(),
       verifies=0 if args.skip_enroll else args.verifies,
       impostor=0 if args.skip_enroll else args.impostor)
    dev.open_sync(None)
    try:
        phase_capture(dev, args.captures)
        if not args.skip_enroll:
            enrolled = phase_enroll(dev, getattr(FPrint.Finger, args.finger.upper()))
            if enrolled is not None:
                phase_verify(dev, enrolled, args.verifies, "genuine")
                phase_verify(dev, enrolled, args.impostor, "impostor")
    except KeyboardInterrupt:
        say("\ninterrupted")
    finally:
        try:
            dev.close_sync(None)
        except GLib.Error:
            pass
        write_summary()
        ev(phase="done")


if __name__ == "__main__":
    main()
