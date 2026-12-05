#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 elan-fingerprint contributors
#
"""pygame front-end for elan_collect.py: tells you what to do, when to swipe,
how long, how many are left, and when you're done.

  cd <repo>/sessions && python3 ../tools/elan_gui.py [collector args]

It starts the collector (which re-execs itself under sudo), tails its
session.jsonl, and watches the raw-frame dump directory for live swipe feedback.
"""
import glob
import json
import os
import subprocess
import sys
import time

import pygame

HERE = os.path.dirname(os.path.abspath(__file__))
WORKER = os.path.join(HERE, "elan_collect.py")
GET_READY_SECS = 3.0
SWIPE_GAP = 0.6  # no new frame for this long => swipe finished

BG, FG = (24, 26, 31), (235, 235, 235)
GREEN, RED, AMBER, BLUE, GREY = (46, 160, 67), (200, 60, 60), (225, 160, 30), (60, 120, 200), (90, 94, 102)


def main():
    label = ""
    if "--label" in sys.argv:
        i = sys.argv.index("--label")
        label = sys.argv[i + 1]
        del sys.argv[i:i + 2]
    start = time.time()
    out = open("run.out", "w")
    proc = subprocess.Popen([sys.executable, WORKER, "--auto", "--no-popup"] + sys.argv[1:],
                            stdout=out, stderr=subprocess.STDOUT)

    pygame.init()
    screen = pygame.display.set_mode((900, 620))
    pygame.display.set_caption("ELAN fingerprint collector")
    big = pygame.font.SysFont("dejavusans", 64, bold=True)
    mid = pygame.font.SysFont("dejavusans", 30)
    small = pygame.font.SysFont("dejavusans", 20)
    clock = pygame.time.Clock()

    sess = None
    jf = None
    plan = None
    log = []  # (text, colour)
    # state machine
    state, state_t = "starting", time.time()   # starting | ready | swipe | wait | done
    title, hint = "Starting...", "Asking for sudo and opening the sensor"
    done_counts = {"capture": 0, "enroll": 0, "verify": 0, "impostor": 0}
    n_frames, last_frame_t, seen_files = 0, 0.0, 0
    swiping = False

    def push(text, colour=FG):
        log.append((text, colour))
        del log[:-9]

    def step_label():
        if not plan:
            return ""
        c, e, v, i = done_counts["capture"], done_counts["enroll"], done_counts["verify"], done_counts["impostor"]
        parts = [f"Swipes {c}/{plan['captures']}"]
        if plan["verifies"] or plan["impostor"]:
            parts += [f"Enroll {e}/{plan['stages']}", f"Verify {v}/{plan['verifies']}",
                      f"Impostor {i}/{plan['impostor']}"]
        return "   ".join(parts)

    def handle(e):
        nonlocal state, state_t, title, hint, plan
        ph = e.get("phase")
        if ph == "plan":
            plan = e
        elif ph == "prompt":
            text = e.get("text", "")
            low = text.lower()
            if "impostor" in low:
                title, hint = "DIFFERENT finger", "Use ANOTHER finger (not your enrolled one)"
            elif "capture" in low:
                title, hint = "Capture swipe", "Same finger every time, one smooth pass"
            elif "verify" in low or "genuine" in low:
                title, hint = "Verify swipe", "Use your ENROLLED finger"
            else:
                title, hint = "Enrollment", "Swipe your finger"
            state, state_t = "ready", time.time()
        elif ph == "capture":
            done_counts["capture"] += 1
            if e.get("outcome") == "ok":
                push(f"capture {e['i']}: OK  {e['frames']} frames, {e['minutiae']} minutiae", GREEN)
            else:
                push(f"capture {e['i']}: {e['outcome']}", RED)
            state, state_t = "wait", time.time()
        elif ph == "enroll" and "step" in e:
            ok = e["outcome"] == "stage_ok"
            if ok:
                done_counts["enroll"] = e["completed"]
            push(f"enroll stage {e['completed']}/{plan['stages'] if plan else '?'}: "
                 f"{'OK' if ok else e['outcome']}", GREEN if ok else RED)
            if plan and e["completed"] >= plan["stages"]:
                state, state_t = "wait", time.time()
                title, hint = "Enrolled", "Preparing verification..."
            else:
                title, hint = "Enrollment", ("Stage accepted - swipe again" if ok else f"Rejected ({e['outcome']}) - swipe again")
                state, state_t = "swipe", time.time()
        elif ph == "enroll":
            if e.get("outcome") != "ok":
                push("ENROLL FAILED: " + e.get("outcome", ""), RED)
                title, hint = "Enroll failed", "Continuing..."
            state, state_t = "wait", time.time()
        elif ph == "verify":
            kind = e["kind"]
            done_counts["verify" if kind == "genuine" else "impostor"] += 1
            good = (e["outcome"] == "MATCH") == (kind == "genuine")
            push(f"{kind} {e['i']}: {e['outcome']}", GREEN if good else RED)
            state, state_t = "wait", time.time()
        elif ph == "done":
            state = "done"

    running = True
    while running:
        for ev_ in pygame.event.get():
            if ev_.type == pygame.QUIT or (ev_.type == pygame.KEYDOWN and ev_.key in (pygame.K_ESCAPE, pygame.K_q)):
                running = False

        # locate session dir + tail events
        if sess is None:
            cands = [d for d in glob.glob("elan-session-*") if os.path.getmtime(d) >= start - 1]
            if cands:
                sess = max(cands)
        if sess and label and not os.path.exists(os.path.join(sess, "label.txt")):
            try:
                open(os.path.join(sess, "label.txt"), "w").write(label + "\n")
            except OSError:
                pass
        if sess and jf is None and os.path.exists(os.path.join(sess, "session.jsonl")):
            jf = open(os.path.join(sess, "session.jsonl"))
        if jf:
            for line in jf.readlines():
                try:
                    handle(json.loads(line))
                except (ValueError, KeyError):
                    pass

        # live frame feedback
        if sess:
            files = glob.glob(os.path.join(sess, "frames", "*.u16"))
            if len(files) > seen_files:
                swipes = {}
                for f in files:
                    swipes.setdefault(os.path.basename(f).split("-")[0], []).append(f)
                newest = max(swipes)
                n_frames = len(swipes[newest])
                last_frame_t, swiping, seen_files = time.time(), True, len(files)
            if swiping and time.time() - last_frame_t > SWIPE_GAP:
                swiping = False

        now = time.time()
        if state == "ready" and now - state_t >= GET_READY_SECS:
            state, state_t = "swipe", now
        if proc.poll() is not None and state != "done":
            title, hint = "Collector exited", f"exit code {proc.returncode} - see run.out"
            state = "done" if jf and plan else "crashed"

        # ---- draw ----
        screen.fill(BG)
        if state in ("starting", "wait"):
            colour, big_text = GREY, "Wait..." if state == "wait" else "Starting"
            sub = "Lift your finger. Next prompt coming." if state == "wait" else hint
        elif state == "ready":
            colour, big_text = AMBER, f"GET READY {max(0, GET_READY_SECS - (now - state_t)):.0f}"
            sub = f"{title}: {hint}"
        elif state == "swipe":
            colour = RED if swiping else GREEN
            big_text = "KEEP MOVING" if swiping else "SWIPE NOW"
            sub = f"{title}: " + ("pass your finger fully across - keep going until the bar stops" if swiping else hint)
        elif state == "done":
            colour, big_text = BLUE, "ALL DONE"
            sub = "You can stop. Close this window and tell Claude."
        else:
            colour, big_text = RED, "ERROR"
            sub = hint
        pygame.draw.rect(screen, colour, (30, 30, 840, 190), border_radius=18)
        t = big.render(big_text, True, (255, 255, 255))
        screen.blit(t, (450 - t.get_width() // 2, 88 if label else 70))
        s = small.render(sub[:90], True, (255, 255, 255))
        screen.blit(s, (450 - s.get_width() // 2, 175))

        if label:
            lt = mid.render("FINGER: " + label, True, (255, 255, 255))
            screen.blit(lt, (450 - lt.get_width() // 2, 38))
        pygame.draw.rect(screen, (45, 48, 55), (30, 240, 840, 34), border_radius=8)
        if n_frames:
            w = min(840, int(840 * n_frames / 40))
            pygame.draw.rect(screen, GREEN if not swiping else AMBER, (30, 240, w, 34), border_radius=8)
        screen.blit(small.render(f"frames from this swipe: {n_frames}   (a good swipe is ~1 second, "
                                 f"roughly 15-40 frames)", True, FG), (36, 282))
        screen.blit(mid.render(step_label(), True, FG), (30, 330))
        y = 385
        for text, c in log[-8:]:
            screen.blit(small.render(text, True, c), (36, y))
            y += 27
        pygame.display.flip()
        clock.tick(30)

    if proc.poll() is None:
        proc.terminate()
    pygame.quit()


if __name__ == "__main__":
    main()
