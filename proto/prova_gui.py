#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 Legolabs srl
"""Prova guidata del nuovo driver, attraverso libfprint (come farebbe il sistema).
Registra l'indice destro, poi verifica con lo stesso dito e con un altro."""
import os, re, subprocess, sys, time

HOME = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ENV = dict(os.environ, FP_TOD_DRIVERS_DIR=f"{HOME}/driver/tod", GX533C_STATE_DIR=f"{HOME}/state",
           G_MESSAGES_DEBUG="libfprint-gx533c")
TEST = f"{HOME}/driver/fp_test"
PRINT = f"{HOME}/state/prova-indice-dx.print"
LOG = open(f"{HOME}/state/prova.log", "a")
TITLE = "Lettore impronte - prova del nuovo driver (Claude)"
N_OK, N_ALTRO = 10, 6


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


def run(args, bar, on_line):
    proc = subprocess.Popen(["stdbuf", "-oL", TEST] + args, env=ENV, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    for line in proc.stdout:
        line = line.rstrip()
        log(line)
        if not on_line(line):
            proc.terminate()
            log("interrotto dall'utente")
            return False
    proc.wait()
    return True


def enroll():
    bar = Bar("Registrazione dell'INDICE DESTRO: tocca il sensore, solleva, e ripeti\nspostando un po' il dito ogni volta (centro, punta, lati).")
    state = {"ok": False}

    def on_line(line):
        m = re.match(r"\s*\[(\d+)/(\d+)\] (ok|again: (.*))", line)
        if m:
            done, total = int(m.group(1)), int(m.group(2))
            extra = "" if m.group(3) == "ok" else "\n(sposta un po' il dito e riprova)"
            return bar.set(100 * done / total, f"Registrazione INDICE DESTRO: {done} di {total}.\nSolleva e tocca di nuovo, spostando un po' il dito.{extra}")
        if line.startswith("enrolled"):
            state["ok"] = True
        return bar.p.poll() is None

    done = run(["enroll", PRINT], bar, on_line)
    bar.close()
    return done and state["ok"]


def verify(n, who, label):
    bar = Bar(f"{who}: tocca il sensore (1 di {n}).")
    res = {"match": 0, "no": 0, "retry": 0, "i": 0}

    def on_line(line):
        m = re.match(r"verify (\d+)/(\d+)", line)
        if m:
            res["i"] = int(m.group(1))
            return bar.set(100 * (res["i"] - 1) / n, f"{who}: tocca il sensore ({res['i']} di {n}).\nFinora: {res['match']} riconosciuti, {res['no']} rifiutati, {res['retry']} da ripetere.")
        if line.strip() == "MATCH":
            res["match"] += 1
        elif line.strip() == "no match":
            res["no"] += 1
        elif line.startswith("  ") and res["i"]:
            res["retry"] += 1
        return bar.p.poll() is None

    done = run(["verify", PRINT, str(n)], bar, on_line)
    bar.close()
    log(f"RISULTATO {label}: {res}")
    return res if done else None


def main():
    log("=== prova avviata")
    if not ask("Il nuovo driver è pronto per la prima prova vera (circa 2 minuti).\n\n"
               "1. Registri l'INDICE DESTRO con 16 tocchi.\n"
               f"2. {N_OK} tocchi di verifica con lo stesso dito, come fai di solito.\n"
               f"3. {N_ALTRO} tocchi con ALTRE dita: devono essere rifiutati.\n\n"
               "Non tocca nulla del sistema: le impronte attuali restano dove sono."):
        log("rimandata"); return 2
    if not enroll():
        info("Registrazione non completata. Dimmelo in chat e guardo cosa è successo."); return 1
    if not ask("Registrazione completata.\n\nOra la verifica: tocca con l'INDICE DESTRO come fai di solito per sbloccare, "
               f"{N_OK} volte.", cancel="Annulla"):
        return 2
    ok = verify(N_OK, "INDICE DESTRO", "stesso dito")
    if ok is None:
        return 1
    if not ask(f"Indice destro: {ok['match']} riconosciuti su {N_OK}.\n\nOra la prova contraria: tocca con ALTRE dita "
               f"(medio, pollice, mano sinistra...), {N_ALTRO} volte. Devono essere tutte rifiutate.", cancel="Salta"):
        log("prova contraria saltata"); return 0
    other = verify(N_ALTRO, "ALTRO DITO", "altre dita")
    if other is None:
        return 1
    info(f"Fatto.\n\nIndice destro: {ok['match']} riconosciuti su {N_OK}.\nAltre dita: {other['match']} accettate su {N_ALTRO} (devono essere 0).\n\nTorna in chat: ho già i risultati.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
