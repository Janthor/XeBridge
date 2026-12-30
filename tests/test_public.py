#!/usr/bin/env python3
"""test_public.py [REF]: what `git archive REF` (HEAD) gives out, which is what gets published, holds no team file, no
binary, no proprietary Intel header, no path or name of a person's machine and no broken link. It first plants one case
of each and sees it caught.

No name is written here: the ones looked for are read from the machine that runs this (login, full name, git e-mail,
disks, the folders above the checkout), from ~/.config/xessb-private-terms and from XESSB_PRIVATE_TERMS, one per line."""
import codecs, io, os, posixpath, pwd, re, subprocess as sp, sys, tarfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TEAM = re.compile(r"docs/(?!images/)|\.claude/|CLAUDE\.md$|\.worktreeinclude$|(lantern|longshot|run)_")
INTEL = "Intel copyrighted " "materials"    # the banner of Intel's proprietary headers
PATHS = re.compile(r"/home/(?!ci\b|runner\b|user\b)\w|/mnt/\w|/run/media/\w|~/Downloads/\w")
EMAIL = re.compile(r"[\w.+-]+@(?:[\w-]+\.)+[A-Za-z]{2,}")
PUBLIC_EMAIL = re.compile(r"@users\.noreply\.github\.com$|^noreply@anthropic\.com$|^git@github\.com$")
GAME = codecs.decode("oybbqobear", "rot13")    # a game that is not to be named in anything published
OTHERS = ("inc/", "release/licenses/")    # other people's texts, with their authors' names and addresses
LINK = re.compile(r'\]\(([^)\s]+)\)|(?:src|href)="([^"]+)"')


def private_terms():
    def git(*args):
        return sp.run(["git", "-C", ROOT, *args], capture_output=True, text=True).stdout.strip()

    me = pwd.getpwuid(os.getuid())
    home = Path.home()
    terms = [me.pw_name, *re.split(r"[ ,]+", me.pw_gecos)]
    terms += [e for e in (git("config", "user.email"), git("config", "--global", "user.email"))
              if e and not PUBLIC_EMAIL.search(e)]
    for disks in (Path("/mnt"), Path("/run/media", me.pw_name)):
        if disks.is_dir():
            terms += [d.name for d in disks.iterdir()]
    common = git("rev-parse", "--path-format=absolute", "--git-common-dir")
    if common and Path(common).parent.is_relative_to(home):
        terms += Path(common).parent.parent.relative_to(home).parts[:1]    # the folder of one's projects
    extra = Path(os.environ.get("XDG_CONFIG_HOME") or home / ".config", "xessb-private-terms")
    terms += os.environ.get("XESSB_PRIVATE_TERMS", "").splitlines()
    terms += extra.read_text().splitlines() if extra.is_file() else []
    # logins of throwaway machines, and ordinary words
    generic = {"root", "user", "runner", "build", "src", "code", "dev", "git", "work", "repos", "projects"}
    return sorted({t.strip() for t in terms if len(t.strip()) >= 3 and t.strip().lower() not in generic})


def problems(files, terms):
    """files: {path: bytes} of an archive."""
    found = []
    names = re.compile("|".join(rf"(?<![^\W_]){re.escape(t)}(?![^\W_])" for t in terms), re.I) if terms else None
    for path, data in files.items():
        if TEAM.match(path):
            found.append(f"{path}: a team file")
        if re.search(r"\.(dll|exe|so|sys)$", path, re.I) or data.startswith((b"MZ", b"\x7fELF", b"!<arch>")):
            found.append(f"{path}: a binary")
        text = "" if data.startswith(b"\x89PNG") else data.decode("utf-8", "replace")
        if re.search(r"(^|/)xefg\w*\.h$", path) or INTEL in text:
            found.append(f"{path}: a proprietary Intel header")
        for n, line in enumerate([path, *text.splitlines()]):    # line 0: the name itself
            what = [m[0] for m in PATHS.finditer(line)] + ([GAME] if GAME in line.lower() else [])
            if not path.startswith(OTHERS):
                what += [e for e in EMAIL.findall(line) if not PUBLIC_EMAIL.search(e)]
                what += [m[0] for m in names.finditer(line)] if names else []
            found += [f"{path}:{n}: {w}" for w in what]
        if path.endswith(".md"):
            for target in (a or b for a, b in LINK.findall(text)):
                target = target.split("#")[0]
                if not target or "://" in target:
                    continue
                full = posixpath.normpath(posixpath.join(posixpath.dirname(path), target))
                if full not in files and not any(f.startswith(full + "/") for f in files):
                    found.append(f"{path}: links to {target}, which is not published")
    return found


def archive(ref):
    tar = sp.run(["git", "-C", ROOT, "archive", "--format=tar", ref], capture_output=True, check=True).stdout
    with tarfile.open(fileobj=io.BytesIO(tar)) as t:
        return {m.name: t.extractfile(m).read() if m.isfile() else m.linkname.encode() for m in t if not m.isdir()}


def selftest():
    clean = {"README.md": b"[l](LICENSE) /home/ci/x name@users.noreply.github.com alicel", "LICENSE": b"x",
             "release/licenses/a": b"Alice bob@" b"example.org"}
    assert problems(clean, ["alice"]) == [], problems(clean, ["alice"])
    for path, data in (("docs/plan.md", b""), ("run_vk.sh", b""), ("a/b.dll", b""), ("a/b", b"\x7fELF"),
                       ("x/xefg_swapchain.h", b""), ("x/other.h", INTEL.encode()), ("a", b"/ho" b"me/someone/x"),
                       ("a", b"/mn" b"t/disk"), ("a", b"/run/med" b"ia/disk"), ("a", b"~/Down" b"loads/x"),
                       ("a", b"bob@" b"example.org"), ("a", b"by Alice."), ("alice_x", b""), ("a", GAME.encode()),
                       ("release/licenses/b", GAME.upper().encode()), ("a.md", b"[x](docs/plan.md)")):
        assert problems({**clean, path: data}, ["alice"]), (path, data)


selftest()
terms = private_terms()
files = archive(sys.argv[1] if len(sys.argv) > 1 else "HEAD")
bad = problems(files, terms)
if bad:
    sys.exit("test_public: FAIL\n  " + "\n  ".join(bad))
print(f"test_public: OK ({len(files)} files, {len(terms)} private terms looked for)")
