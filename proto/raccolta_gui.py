# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 Legolabs srl
"""Raccolta guidata di tocchi con una finestrella (zenity).

Salva i frame grezzi in ~/goodix533c/data/<etichetta>/ : restano su questo PC.
Si puo' interrompere in qualsiasi momento con Annulla e riprendere dopo:
le fasi gia' complete vengono saltate.
"""
import os
import subprocess
import sys
import time

import numpy as np

import gx533c

DATA = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "data")

PHASES = [
    ("A_enroll", 20, "INDICE DESTRO - registrazione",
     "Appoggia l'INDICE DESTRO 20 volte.\n\nCome quando registri un'impronta: a ogni tocco sposta un po' il dito "
     "(centro, punta, lato sinistro, lato destro, un po' ruotato)."),
    ("A_verify", 25, "INDICE DESTRO - uso normale",
     "Ancora l'INDICE DESTRO, 25 volte.\n\nStavolta tocca in modo naturale e svelto, come quando sblocchi il PC, "
     "senza pensarci troppo."),
    ("B", 12, "MEDIO DESTRO", "Ora il MEDIO DESTRO, 12 volte, spostandolo un po' a ogni tocco."),
    ("C", 12, "INDICE SINISTRO", "Ora l'INDICE SINISTRO, 12 volte, spostandolo un po' a ogni tocco."),
    ("D", 12, "POLLICE DESTRO", "Ora il POLLICE DESTRO, 12 volte, spostandolo un po' a ogni tocco."),
    ("E", 12, "MEDIO SINISTRO", "Infine il MEDIO SINISTRO, 12 volte, spostandolo un po' a ogni tocco."),
]
TITLE = "Lettore impronte - raccolta dati (Claude)"


def ask(text, ok="Inizia", cancel="Piu' tardi"):
    return subprocess.call(["zenity", "--question", "--title", TITLE, "--width", "460", "--text", text,
                            "--ok-label", ok, "--cancel-label", cancel], stderr=subprocess.DEVNULL) == 0


class Progress:
    def __init__(self, text):
        self.p = subprocess.Popen(["zenity", "--progress", "--title", TITLE, "--width", "460", "--text", text,
                                   "--percentage", "0", "--auto-close", "--cancel-label", "Interrompi"],
                                  stdin=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)

    def set(self, percent, text):
        if self.p.poll() is not None:
            return False
        try:
            self.p.stdin.write(f"# {text}\n{percent}\n")
            self.p.stdin.flush()
        except BrokenPipeError:
            return False
        return True

    def cancelled(self):
        return self.p.poll() is not None

    def close(self):
        try:
            self.p.stdin.write("100\n")
            self.p.stdin.close()
        except (BrokenPipeError, ValueError):
            pass
        try:
            self.p.wait(2)
        except subprocess.TimeoutExpired:
            self.p.kill()


def frame(s, finger, dac, tx=True):
    return np.array(s.get_image(finger, dac, tx), dtype=np.uint16).reshape(gx533c.HEIGHT, gx533c.WIDTH)


def count_saved(label):
    d = os.path.join(DATA, label)
    return len([f for f in os.listdir(d) if f.endswith(".npz")]) if os.path.isdir(d) else 0


def run_phase(s, label, total, head, prog):
    out = os.path.join(DATA, label)
    os.makedirs(out, mode=0o700, exist_ok=True)
    done = count_saved(label)
    while done < total:
        if not prog.set(int(100 * done / total), f"{head}\n\nTocco {done + 1} di {total}: APPOGGIA il dito"):
            return False
        ev = s.wait_down(300, prog.cancelled)
        if ev is None:
            return False
        touch, areas = ev
        t0 = time.monotonic()
        frames, times = [], []
        for _ in range(3):                      # back to back: touches can be very short
            frames.append(frame(s, True, s.calib.dac_h))
            times.append(time.monotonic() - t0)
        name = os.path.join(out, f"{done:04d}.npz")
        np.savez_compressed(name, frames=np.stack(frames), times=np.array(times),
                            fdt=np.array(areas, dtype="<u2"), idle_fdt=np.array(s.ref, dtype="<u2"),
                            touch=touch, bg_l=s.bg_l, bg_off=s.bg_off, dac_h=s.calib.dac_h, dac_l=s.calib.dac_l,
                            stamp=time.time())
        os.chmod(name, 0o600)
        done += 1
        prog.set(int(100 * done / total), f"{head}\n\nTocco {done} di {total} fatto: SOLLEVA il dito")
        s.wait_up(20, prog.cancelled)
        time.sleep(0.05)
    return True


def main():
    os.makedirs(DATA, mode=0o700, exist_ok=True)
    os.chmod(DATA, 0o700)
    todo = [p for p in PHASES if count_saved(p[0]) < p[1]]
    if not todo:
        print("raccolta gia' completa")
        return 0
    if "--resume" not in sys.argv and not ask("Per scrivere il nuovo driver del lettore di impronte mi servono dei tocchi veri "
               "su cui tarare e misurare il riconoscimento.\n\n"
               f"Sono {sum(p[1] - count_saved(p[0]) for p in todo)} tocchi in {len(todo)} fasi, 3-4 minuti in tutto.\n"
               "I dati restano solo su questo PC (~/goodix533c/data).\n\nLo facciamo adesso?"):
        print("rimandato dall'utente")
        return 2
    s = gx533c.FingerSensor()
    try:
        s.open()
        s.bg_l = frame(s, False, s.calib.dac_l)
        s.bg_off = frame(s, False, s.calib.dac_l, tx=False)
        if (s.bg_l >= 4090).mean() > 0.02 or s.bg_l.mean() < 1500:
            raise RuntimeError("il sensore non era libero all'avvio: riprova senza toccarlo")
        for label, total, head, text in todo:
            if count_saved(label):
                text = f"Riprendiamo da dove eravamo ({count_saved(label)} di {total} gia' fatti).\n\n" + text
            if not ask(text, ok="Pronto", cancel="Interrompi"):
                print("interrotto prima di", label)
                return 3
            prog = Progress(head)
            ok = run_phase(s, label, total, head, prog)
            prog.close()
            if not ok:
                print("interrotto durante", label, "- salvati", count_saved(label))
                return 3
            print("fase", label, "completa:", count_saved(label))
    finally:
        s.close()
    subprocess.call(["zenity", "--info", "--title", TITLE, "--width", "380", "--text",
                     "Fatto, grazie! Puoi tornare a quello che stavi facendo."], stderr=subprocess.DEVNULL)
    print("raccolta completa")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as e:                      # noqa: BLE001 - report anything to the log
        import traceback
        traceback.print_exc()
        subprocess.call(["zenity", "--error", "--title", TITLE, "--width", "420", "--text",
                         f"La raccolta si e' fermata per un errore:\n{type(e).__name__}: {e}\n\n"
                         "Nessun problema: i tocchi gia' fatti sono salvati."], stderr=subprocess.DEVNULL)
        sys.exit(1)
