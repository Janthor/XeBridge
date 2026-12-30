#!/usr/bin/env python3
"""prune.py LIST [--keep LIST_THAT_STAYS] [--delete]: removes the judged recordings and screenshots named in LIST
(tab separated: path from the project root, bytes, date to the minute, apagar|esvaziar, kind). Without --delete it only
says what it would do. There is no undo: anything that does not match the list exactly is skipped. The output is in
Portuguese, for the user who runs it."""
import argparse, os, shutil, stat, sys, time
from pathlib import Path

GONE, EMPTY = "já não existe", "já está vazio"

def entry(line):
    """(path, bytes, date, action), or None for a line that must not become an action."""
    f = line.split("\t")
    if len(f) == 5 and f[0] and f[1].isdecimal() and f[3] in ("apagar", "esvaziar"):
        return f[0], int(f[1]), f[2], f[3]

def why_skip(root, rel, size, date, action, keep):
    """Why this file must be left alone (None: act on it), and its stat."""
    path = os.path.join(root, rel)
    if os.path.isabs(rel) or ".." in Path(rel).parts:
        return "caminho absoluto ou com '..'", None
    # test-out itself is not resolved: a test-out that is a link elsewhere makes everything fall outside
    if not os.path.realpath(path).startswith(os.path.join(root, "test-out", "")):
        return "fora de test-out/", None
    try:
        st = os.lstat(path)
    except FileNotFoundError:
        return GONE, None
    if not stat.S_ISREG(st.st_mode):
        return "é link ou não é arquivo comum", st
    if os.path.realpath(path) in keep:
        return "está na lista do que fica", st
    if action == "esvaziar" and st.st_size == 0:
        return EMPTY, st
    if st.st_size != size or time.strftime("%Y-%m-%d %H:%M", time.localtime(st.st_mtime)) != date:
        return "tamanho ou data diferente da lista", st
    if action == "esvaziar" and st.st_nlink > 1:  # truncating would also empty the other name
        return "tem outro nome no disco (hard link)", st
    return None, st

def main():
    ap = argparse.ArgumentParser(description="Apaga ou esvazia os arquivos de teste de uma lista.")
    ap.add_argument("list", metavar="LISTA")
    ap.add_argument("--keep", metavar="LISTA_QUE_FICA", help="o que está aqui não é tocado")
    ap.add_argument("--delete", action="store_true", help="age de verdade; sem isto, só simula")
    ap.add_argument("--root", default=Path(__file__).resolve().parent.parent, help="raiz do projeto")
    args = ap.parse_args()
    root = os.path.realpath(args.root)
    try:  # both lists are read in full before anything is touched
        lines = Path(args.list).read_text(encoding="utf-8").splitlines()
        kept = Path(args.keep).read_text(encoding="utf-8").splitlines() if args.keep else []
    except (OSError, UnicodeError) as e:
        sys.exit(f"Não consegui ler a lista, nada foi feito: {e}")
    keep = {os.path.realpath(os.path.join(root, l.split("\t")[0])) for l in kept if l and not l.startswith("#")}

    done = {"apagar": 0, "esvaziar": 0}
    skipped, bad, errors, freed = {}, [], [], 0
    for line in lines:
        if not line or line.startswith("#"):
            continue
        e = entry(line)
        if not e:
            bad.append(line)
            continue
        rel, size, date, action = e
        try:
            reason, st = why_skip(root, rel, size, date, action, keep)
            if reason:
                skipped.setdefault(reason, []).append(rel)
                continue
            if args.delete:
                path = os.path.join(root, rel)
                if action == "apagar":
                    os.remove(path)
                else:
                    os.truncate(path, 0)
                    os.utime(path, ns=(st.st_atime_ns, st.st_mtime_ns))  # stalls.py reads the screenshot's time
        except (OSError, ValueError) as err:
            errors.append(f"{rel}: {err}")
            continue
        done[action] += 1
        freed += st.st_size

    def examples(items):
        for i in items[:10]:
            print(f"    {i}")
        if len(items) > 10:
            print(f"    ... e mais {len(items) - 10}")

    print("APAGANDO DE VERDADE." if args.delete else "SIMULAÇÃO: nada foi tocado. Para agir, acrescente --delete.")
    if not args.keep:
        print("Aviso: sem --keep, a lista do que fica não foi consultada.")
    print(f"{'Apagados' if args.delete else 'Apagaria'}: {done['apagar']} arquivos")
    print(f"{'Esvaziados' if args.delete else 'Esvaziaria'}: {done['esvaziar']} arquivos")
    print(f"{'Pulados' if args.delete else 'Pularia'}: {sum(map(len, skipped.values()))}")
    for reason, items in skipped.items():
        print(f"  {reason}: {len(items)}")
        if reason not in (GONE, EMPTY):
            examples(items)
    if bad:
        print(f"Linhas fora do formato, ignoradas: {len(bad)}")
        examples(bad)
    if errors:
        print(f"ERROS: {len(errors)}")
        examples(errors)
    print(f"Total {'liberado' if args.delete else 'que sairia'}: {freed / 2**20:.0f} MiB")
    print(f"Espaço livre no disco agora: {shutil.disk_usage(root).free / 2**30:.1f} GiB")
    sys.exit(1 if errors else 0)

if __name__ == "__main__":
    main()
