#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 Legolabs srl
"""Confronto fianco a fianco: vecchio driver Goodix contro il nuovo driver.

Stesso dito, stessi momenti, blocchi alternati e senza dire quale driver sta
leggendo. Il vecchio gira come amministratore con il suo stato vero (pkexec),
il nuovo come utente con una registrazione fresca in una cartella a parte.
"""
import getpass, os, re, shutil, statistics, subprocess, sys, time

HOME = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TEST = f"{HOME}/driver/fp_test"
HELPER = f"{HOME}/driver/blob_helper.sh"
STATE = f"{HOME}/state/confronto"
LOG = open(f"{HOME}/state/confronto.log", "a")
TITLE = "Lettore impronte - confronto vecchio/nuovo (Claude)"
ROOT_PRINT = "/run/gx533c-confronto/g.print"
MY_PRINT = f"{STATE}/mio.print"
FINGERS = {1: "pollice sinistro", 2: "indice sinistro", 3: "medio sinistro", 4: "anulare sinistro", 5: "mignolo sinistro",
           6: "pollice destro", 7: "indice destro", 8: "medio destro", 9: "anulare destro", 10: "mignolo destro"}
NAMES = {"G_old": "Goodix, registrazione che avevi", "G_new": "Goodix, registrazione fresca", "mine": "Nuovo driver, registrazione fresca"}


def log(msg):
    LOG.write(f"{time.strftime('%H:%M:%S')} {msg}\n"); LOG.flush()


def ask(text, ok="Pronto", cancel="Annulla"):
    return subprocess.run(["zenity", "--question", "--title", TITLE, "--width", "520", "--text", text,
                           "--ok-label", ok, "--cancel-label", cancel]).returncode == 0


def info(text):
    subprocess.run(["zenity", "--info", "--title", TITLE, "--width", "620", "--text", text])


class Bar:
    def __init__(self, text):
        self.p = subprocess.Popen(["zenity", "--progress", "--title", TITLE, "--width", "560", "--text", text,
                                   "--percentage", "0", "--auto-close"], stdin=subprocess.PIPE, text=True)

    def set(self, pct, text):
        try:
            self.p.stdin.write(f"{max(0, min(99, int(pct)))}\n# {text}\n"); self.p.stdin.flush()
            return self.p.poll() is None
        except BrokenPipeError:
            return False

    def close(self):
        try:
            self.p.stdin.write("100\n"); self.p.stdin.close()
        except BrokenPipeError:
            pass
        self.p.wait()


class Cancelled(Exception):
    pass


class Server:
    """One fp_test in serve mode. Lines starting with '@' are its answers."""

    def __init__(self, tag, argv, env=None):
        self.tag, self.dead, self.head, self.deaths = tag, False, [], []
        self.p = subprocess.Popen(argv, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
        while True:
            line = self.p.stdout.readline()
            if not line:
                self.dead = True
                break
            line = line.rstrip()
            if line.startswith("@ "):
                log(f"[{tag}] {line}")
                self.head.append(line[2:].split(" ", 1))
                if line.startswith(("@ READY", "@ NOCACHE", "@ NODEVICE", "@ BAD")):
                    break
        self.ready = any(h[0] == "READY" for h in self.head)

    def cmd(self, line, on_event):
        """Send a command, feed its events to on_event(words). False if the server died."""
        if self.dead:
            return False
        try:
            self.p.stdin.write(line + "\n"); self.p.stdin.flush()
        except BrokenPipeError:
            self.dead = True
            return False
        while True:
            out = self.p.stdout.readline()
            if not out:
                self.dead = True
                log(f"[{self.tag}] il processo è terminato durante: {line}")
                return False
            out = out.rstrip()
            if not out.startswith("@ "):
                if "best:" in out:
                    log(f"[{self.tag}] {out.split('DEBUG:')[-1].strip()}")
                continue
            log(f"[{self.tag}] {out}")
            words = out[2:].split(" ")
            if words[0] == "DONE":
                return True
            if words[0] == "DIED":
                # the helper starts the old driver again: wait for it
                self.deaths.append((line, words[1]))
                while True:
                    nxt = self.p.stdout.readline()
                    if not nxt:
                        self.dead = True
                        return False
                    if nxt.startswith("@ "):
                        log(f"[{self.tag}] {nxt.rstrip()}")
                    if nxt.startswith("@ READY"):
                        return False
            if on_event(words) is False:
                self.close()
                raise Cancelled()

    def close(self):
        try:
            self.p.stdin.close()      # the server lets go of the sensor by itself
        except Exception:
            pass
        try:
            self.p.wait(timeout=8)
        except Exception:
            pass
        self.dead = True


def enroll(server, path, bar, base, span, label):
    state = {"ok": False, "why": ""}

    def on_event(w):
        if w[0] == "E":
            done, total = int(w[1]), int(w[2])
            again = "" if w[3] == "ok" else "\n(sposta un po' il dito e riprova)"
            return bar.set(base + span * done / max(total, 1),
                           f"{label}\nINDICE DESTRO: tocca, solleva e ripeti spostando un po' il dito.\nFatti {done} di {total}.{again}")
        if w[0] == "ENROLLED":
            state["ok"] = True
        if w[0] in ("FAILED", "OPENFAIL"):
            state["why"] = " ".join(w[1:])
        return bar.p.poll() is None

    bar.set(base, f"{label}\nPreparazione del sensore...")
    server.cmd(f"enroll {path}", on_event)
    return state["ok"], state["why"]


def block(server, command, n, bar, pct, text, sink):
    def on_event(w):
        if w[0] == "T":
            return bar.set(pct, f"{text}\n\n►  TOCCA ORA  ({w[1]} di {w[2]})")
        if w[0] == "R":
            sink.append((w[1], int(w[2]), " ".join(w[3:])))
            return bar.set(pct, f"{text}\n\nletto, solleva il dito...")
        if w[0] == "OPENFAIL":
            sink.append(("error", 0, " ".join(w[1:])))
        return bar.p.poll() is None

    bar.set(pct, f"{text}\n\nSOLLEVA IL DITO, un attimo...")
    time.sleep(2.0)
    before = len(sink)
    if not server.cmd(command.replace("{n}", str(n)), on_event):
        sink.append(("crash", 0, "il driver è terminato"))
    log(f"blocco {server.tag} {command.split()[0]}: {sink[before:]}")


def summarise(results):
    lines = []
    for rnd, title in (("normale", "Tocchi normali"), ("scomodi", "Tocchi scomodi"), ("altre", "Altre dita (devono essere rifiutate)")):
        lines.append(title + ":")
        for cfg in ("G_old", "G_new", "mine"):
            r = results.get((cfg, rnd))
            if not r:
                continue
            kinds = [k for k, _, _ in r]
            times = [ms for k, ms, _ in r if k in ("match", "nomatch")]
            med = f", tempo mediano {statistics.median(times) / 1000:.1f} s, massimo {max(times) / 1000:.1f} s" if times else ""
            extra = "".join(f", {kinds.count(k)} {name}" for k, name in (("retry", "da ripetere"), ("error", "errori"), ("crash", "crash")) if kinds.count(k))
            what = "accettate" if rnd == "altre" else "riconosciuti"
            lines.append(f"   {NAMES[cfg]}: {kinds.count('match')} {what} su {len(r)}{extra}{med}")
    return "\n".join(lines)


def main():
    log("=== confronto avviato")
    if not ask("Confronto tra il vecchio driver Goodix e il nuovo.\n\n"
               "• Ti chiede la password una volta: il vecchio driver deve girare come amministratore, con il suo stato vero.\n"
               "• Registri l'INDICE DESTRO una volta per driver, poi tocchi a blocchi di 5 senza sapere quale driver sta leggendo.\n"
               "• Tre giri: tocchi normali, tocchi scomodi (di punta, di lato, storti, veloci), altre dita.\n\n"
               "Sono circa 110 tocchi, 6-7 minuti. Durante la prova non bloccare lo schermo.\n"
               "Tra un blocco e l'altro c'è una pausa di 2 secondi: SOLLEVA il dito e aspetta «TOCCA ORA».\n"
               "Nel terzo giro usa solo dita MAI registrate.", cancel="Più tardi"):
        log("rimandato"); return 2

    shutil.rmtree(STATE, ignore_errors=True)
    os.makedirs(STATE, mode=0o700)
    old = Server("goodix", ["pkexec", HELPER, getpass.getuser()])
    head = dict((h[0], h[1] if len(h) > 1 else "") for h in old.head)
    if not old.ready:
        log(f"vecchio driver non disponibile: {old.head}")
        info("Non sono riuscito ad avviare il vecchio driver in sicurezza (password annullata, oppure il suo stato non è dove me lo aspetto).\n\nNon ho toccato nulla. Torna in chat: guardo il motivo.")
        old.close(); return 1
    stored = sorted({int(m.group(1), 16) for m in re.finditer(r"/goodix-tod/[^/ ]+/([0-9a-f])(?= |$)", head.get("STORE", ""))})
    store_dir = (re.search(r"(\S*/goodix-tod)/", head.get("STORE", "")) or [None, None])[1]
    log(f"dita registrate con Goodix: {stored}, cartella {store_dir}")
    mine = Server("nuovo", ["stdbuf", "-oL", TEST, "serve"],
                  env=dict(os.environ, FP_TOD_DRIVERS_DIR=f"{HOME}/driver/tod", GX533C_STATE_DIR=STATE, G_MESSAGES_DEBUG="libfprint-gx533c",
                           GX533C_DUMP_DIR=f"{HOME}/state/dump/confronto"))
    if not mine.ready:
        info("Il nuovo driver non parte. Torna in chat."); old.close(); mine.close(); return 1

    results, configs = {}, {}
    bar = Bar("Preparazione...")
    if head.get("OLDPRINT") == "yes":
        old.cmd(f"delete {ROOT_PRINT}", lambda w: True)
    try:
        # --- registrazioni fresche
        ok, why = enroll(old, ROOT_PRINT, bar, 0, 8, "Registrazione 1 di 2")
        log(f"registrazione fresca Goodix: {ok} {why}")
        if ok:
            configs["G_new"] = (old, f"verify {{n}} {ROOT_PRINT}")
        if stored and store_dir:
            configs["G_old"] = (old, f"identify {{n}} {store_dir}")
        ok, why = enroll(mine, MY_PRINT, bar, 8, 8, "Registrazione 2 di 2")
        log(f"registrazione fresca nuovo: {ok} {why}")
        if ok:
            configs["mine"] = (mine, f"verify {{n}} {MY_PRINT}")
        if "mine" not in configs or not (set(configs) - {"mine"}):
            raise RuntimeError(f"mancano le registrazioni: {sorted(configs)}")

        # --- giri a blocchi alternati
        free = [FINGERS[f] for f in (8, 9, 3, 4, 10, 5, 6, 1, 2) if f not in stored][:4]
        rounds = [("normale", 5, 2, "INDICE DESTRO, come fai di solito per sbloccare."),
                  ("scomodi", 5, 2, "INDICE DESTRO, ma scomodo: di punta, di lato, storto, veloce. Cambia ogni volta."),
                  ("altre", 3, 2, "ALTRE DITA, mai registrate: " + ", ".join(free) + ". Cambia dito ogni volta.")]
        order = [c for c in ("G_old", "mine", "G_new") if c in configs]
        plan = []
        for ri, (rnd, n, reps, text) in enumerate(rounds):
            cfgs = order if ri % 2 == 0 else order[::-1]
            if rnd == "altre" and "G_old" not in configs:
                cfgs = [c for c in cfgs]
            for _ in range(reps):
                for c in cfgs:
                    plan.append((rnd, c, n, text))
        last = None
        for bi, (rnd, c, n, text) in enumerate(plan):
            if rnd != last:
                bar.set(16 + 84 * bi / len(plan), "pausa")
                if not ask({"normale": "Registrazioni fatte.\n\nPrimo giro: tocchi NORMALI con l'indice destro, come fai di solito.",
                            "scomodi": "Secondo giro: tocchi SCOMODI con l'indice destro (di punta, di lato, storti, veloci).",
                            "altre": "Terzo giro: ALTRE DITA, mai registrate (" + ", ".join(free) + ").\nDevono essere rifiutate."}[rnd],
                           ok="Avanti"):
                    raise Cancelled()
                last = rnd
            server, command = configs[c]
            block(server, command, n, bar, 16 + 84 * bi / len(plan), f"Blocco {bi + 1} di {len(plan)} — {text}",
                  results.setdefault((c, rnd), []))
        done = True
    except Cancelled:
        log("interrotto dall'utente"); done = False
    except RuntimeError as e:
        log(f"errore: {e}"); done = False
    bar.close()

    # --- pulizia: togli dal vecchio driver la registrazione di prova
    if not old.dead and "G_new" in configs:
        old.cmd(f"delete {ROOT_PRINT}", lambda w: True)
    for s in (old, mine):
        if not s.dead:
            try:
                s.p.stdin.write("quit\n"); s.p.stdin.flush()
            except Exception:
                pass
        s.close()
    text = summarise(results)
    if old.deaths:
        text += f"\n\nIl vecchio driver è terminato da solo {len(old.deaths)} volte durante la prova."
        log(f"terminazioni del vecchio driver: {old.deaths}")
    log("RISULTATI\n" + text)
    log(f"dettaglio: { {f'{c}/{r}': v for (c, r), v in results.items()} }")
    info(("Confronto finito.\n\n" if done else "Confronto interrotto, ecco quello che c'è.\n\n") + (text or "nessun dato") + "\n\nTorna in chat: ho già tutto.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
