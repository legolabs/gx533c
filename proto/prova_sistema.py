#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 Legolabs srl
"""Registrazione e verifica attraverso il servizio di sistema (fprintd), a driver installato."""
import os, re, subprocess, sys, time

LOG = open(os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "state/sistema.log"), "a")
TITLE = "Lettore impronte - registrazione nel sistema (Claude)"
STAGES, N = 16, 5


def log(msg):
    LOG.write(f"{time.strftime('%H:%M:%S')} {msg}\n"); LOG.flush()


def ask(text, ok="Pronto", cancel="Più tardi"):
    return subprocess.run(["zenity", "--question", "--title", TITLE, "--width", "480", "--text", text,
                           "--ok-label", ok, "--cancel-label", cancel]).returncode == 0


def info(text):
    subprocess.run(["zenity", "--info", "--title", TITLE, "--width", "480", "--text", text])


class Bar:
    def __init__(self, text):
        self.p = subprocess.Popen(["zenity", "--progress", "--title", TITLE, "--width", "520", "--text", text,
                                   "--percentage", "0", "--auto-close"], stdin=subprocess.PIPE, text=True)

    def set(self, pct, text):
        try:
            self.p.stdin.write(f"{min(99, int(pct))}\n# {text}\n"); self.p.stdin.flush()
            return self.p.poll() is None
        except BrokenPipeError:
            return False

    def close(self):
        try:
            self.p.stdin.write("100\n"); self.p.stdin.close()
        except BrokenPipeError:
            pass
        self.p.wait()


def run(cmd, on_line):
    proc = subprocess.Popen(["stdbuf", "-oL"] + cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    for line in proc.stdout:
        line = line.rstrip(); log(line)
        if not on_line(line):
            proc.terminate(); log("interrotto"); return None
    return proc.wait()


def enroll():
    bar = Bar("Registrazione dell'INDICE DESTRO nel sistema: tocca, solleva e ripeti\nspostando un po' il dito ogni volta (centro, punta, lati).")
    st = {"n": 0, "done": False}

    def on_line(line):
        if "enroll-stage-passed" in line:
            st["n"] += 1
        elif "enroll-completed" in line:
            st["done"] = True
        extra = "" if "stage-passed" in line or "Enrolling" in line else "\n(sposta un po' il dito e riprova)"
        return bar.set(100 * st["n"] / STAGES, f"Registrazione INDICE DESTRO: {st['n']} di {STAGES}.\nSolleva e tocca di nuovo, spostando un po' il dito.{extra}")

    rc = run(["fprintd-enroll", "-f", "right-index-finger"], on_line)
    bar.close()
    return rc is not None and st["done"]


def verify():
    bar = Bar(f"Verifica: tocca il sensore con l'INDICE DESTRO (1 di {N}).")
    ok = 0
    for i in range(N):
        if not bar.set(100 * i / N, f"Verifica: tocca il sensore con l'INDICE DESTRO ({i + 1} di {N}).\nFinora riconosciuti: {ok}."):
            break
        res = {"m": False}

        def on_line(line):
            if "verify-match" in line:
                res["m"] = True
            return bar.p.poll() is None

        if run(["fprintd-verify"], on_line) is None:
            break
        ok += res["m"]
    bar.close()
    log(f"RISULTATO verifica sistema: {ok} su {N}")
    return ok


def main():
    log("=== registrazione nel sistema")
    if not ask("Il nuovo driver è installato e il sistema lo vede.\n\nOra registro l'INDICE DESTRO nel sistema (16 tocchi), "
               f"poi {N} tocchi di verifica. Circa un minuto.\n\nLe altre dita le aggiungi quando vuoi da Impostazioni → Utenti."):
        log("rimandata"); return 2
    if not enroll():
        info("Registrazione non completata. Dimmelo in chat e guardo cosa è successo."); return 1
    ok = verify()
    info(f"Fatto: indice destro registrato nel sistema, {ok} riconoscimenti su {N}.\n\nTorna in chat: ho già i risultati.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
