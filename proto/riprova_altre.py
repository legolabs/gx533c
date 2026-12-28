#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 Legolabs srl
"""Controllo mirato: altre dita contro la registrazione del confronto, con i punteggi."""
import os, re, subprocess, sys, time

HOME = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ENV = dict(os.environ, FP_TOD_DRIVERS_DIR=f"{HOME}/driver/tod", GX533C_STATE_DIR=f"{HOME}/state/confronto",
           G_MESSAGES_DEBUG="libfprint-gx533c")
LOG = open(f"{HOME}/state/riprova.log", "a")
TITLE = "Lettore impronte - controllo altre dita (Claude)"
N = 8


def log(m):
    LOG.write(f"{time.strftime('%H:%M:%S')} {m}\n"); LOG.flush()


def phase(n, who, hint, dump):
    env = dict(ENV, GX533C_DUMP_DIR=f"{HOME}/state/dump/{dump}")
    bar = subprocess.Popen(["zenity", "--progress", "--title", TITLE, "--width", "520", "--text", "Preparo il sensore...", "--percentage", "0", "--auto-close"],
                           stdin=subprocess.PIPE, text=True)
    proc = subprocess.Popen(["stdbuf", "-oL", f"{HOME}/driver/fp_test", "verify", f"{HOME}/state/confronto/mio.print", str(n)],
                            env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    acc = rej = 0
    for line in proc.stdout:
        line = line.rstrip(); log(line)
        m = re.match(r"verify (\d+)/(\d+)", line)
        try:
            if m:
                bar.stdin.write(f"{100 * (int(m.group(1)) - 1) // n}\n# {who}: tocca ora, {m.group(1)} di {n}.\\n{hint}\n"); bar.stdin.flush()
        except BrokenPipeError:
            proc.terminate(); break
        if line.strip() == "MATCH":
            acc += 1
        elif line.strip() == "no match":
            rej += 1
    proc.wait()
    try:
        bar.stdin.write("100\n"); bar.stdin.close()
    except Exception:
        pass
    log(f"RISULTATO {dump}: {acc} accettati, {rej} rifiutati su {n}")
    return acc, rej


def ask(text, ok="Pronto", cancel="Più tardi"):
    return subprocess.run(["zenity", "--question", "--title", TITLE, "--width", "520", "--ok-label", ok, "--cancel-label", cancel, "--text", text]).returncode == 0


log("=== controllo altre dita, secondo giro")
if not ask("Rifacciamo il controllo, con calma.\n\n"
           "Prima parte: 10 tocchi SOLO con dita diverse dall'indice destro\n"
           "(medio, anulare, mignolo, pollice, dita della mano sinistra). Cambia dito ogni volta.\n\n"
           "Seconda parte: 5 tocchi con l'indice destro, per confronto."):
    log("rimandato"); sys.exit(2)
a1, r1 = phase(10, "ALTRO DITO (NON l'indice destro)", "Devono essere tutti rifiutati.", "altre")
if not ask(f"Altre dita: {a1} accettate, {r1} rifiutate.\n\nOra 5 tocchi con l'INDICE DESTRO.", ok="Avanti", cancel="Salta"):
    sys.exit(0)
a2, r2 = phase(5, "INDICE DESTRO", "Devono essere riconosciuti.", "indice")
subprocess.run(["zenity", "--info", "--title", TITLE, "--width", "480", "--text",
                f"Altre dita: {a1} accettate, {r1} rifiutate su 10.\nIndice destro: {a2} riconosciuti su 5.\n\nTorna in chat: ho i punteggi e le immagini."])
