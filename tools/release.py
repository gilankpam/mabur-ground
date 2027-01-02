#!/usr/bin/env python3
"""mabur-ground releases: the pin rule, the GS version rule, release notes.

GS releases are tagged v0.MINOR.PATCH, and MINOR is the drone release minor
they pair with: GS v0.M.x works with drone v0.M.x. The drone<->GS contract
(RC_VERSION, the CAP_* constants, the drone parameter table) is read by
mabur's own tools/release.py from the mabur checkout, so there is one
definition of it.

Pin rule: a PR may pin third_party/mabur to a mabur branch commit; master and
v* tags must pin a commit on mabur master.

  release.py pin-check [--ref REF]       exit 1 if REF's pin is off mabur master
  release.py check <tag>                 exit 1 if <tag> breaks either rule
  release.py package-meta --version V --sha S --board B --out DIR
  release.py notes --version V --sha S --build-info F [--build-info F ...] --files DIR
  release.py sidequest --version-code N --apk-url URL (--token TOK | --token-env VAR) [--dry-run]

notes and package-meta take the version's section of CHANGELOG.md as committed
at --sha (docs/releases.md); without one they use the commit titles.

The mabur checkout is third_party/mabur (--mabur DIR to override); it needs
mabur's tags and origin/master fetched.
"""
import argparse
import contextlib
import hashlib
import importlib.util
import json
import os
import re
import subprocess
import sys
import urllib.error
import urllib.request

TAG_RE = re.compile(r"^v(\d+)\.(\d+)\.(\d+)$")
SIDEQUEST_VERSION_WEBHOOK = "https://sdq.st/version-webhook/{version_code}/{token}"


def _git(repo, *args, check=True):
    return subprocess.run(["git", "-C", repo, *args], check=check,
                          capture_output=True, text=True)


def _key(tag):
    return tuple(int(x) for x in TAG_RE.match(tag).groups())


def load_mabur(mabur_dir):
    """mabur's tools/release.py, imported from the checkout."""
    path = os.path.join(mabur_dir, "tools", "release.py")
    spec = importlib.util.spec_from_file_location("mabur_release", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def pin(ref="HEAD"):
    """The mabur commit `ref` pins as third_party/mabur."""
    return _git(".", "rev-parse", f"{ref}:third_party/mabur").stdout.strip()


def pin_on_master(mabur_dir, sha, master="origin/master"):
    return _git(mabur_dir, "merge-base", "--is-ancestor", sha, master,
                check=False).returncode == 0


def _drone_tags(mabur_dir):
    tags = _git(mabur_dir, "tag", "--list", "v*").stdout.split()
    return sorted((t for t in tags if TAG_RE.match(t)), key=_key, reverse=True)


def drone_tag_for(mabur_dir, minor):
    """The newest mabur v0.<minor>.* tag, or None."""
    for t in _drone_tags(mabur_dir):
        if _key(t)[:2] == (0, minor):
            return t
    return None


def contract_in(mabur_dir, ref):
    """The contract at `ref` of the mabur repo, read by mabur's own code."""
    mod = load_mabur(mabur_dir)
    with contextlib.chdir(mabur_dir):
        return mod.contract_at(ref)


def paired_drone_tag(mabur_dir, contract):
    """The newest mabur v* tag whose contract equals `contract`, or None."""
    for t in _drone_tags(mabur_dir):
        if contract_in(mabur_dir, t) == contract:
            return t
    return None


def check_tag(tag, ground_tags, pin_sha, pin_ok, drone_tag, changes):
    """None when `tag` follows the pin and version rules, else the reason."""
    m = TAG_RE.match(tag)
    if not m:
        return f"{tag}: release tags are vMAJOR.MINOR.PATCH (e.g. v0.1.0)"
    minor = int(m.group(2))
    if not pin_ok:
        return (f"{tag} pins mabur {pin_sha[:8]}, which is not on mabur master. "
                f"Merge the mabur PR first and move the pin to its merge commit.")
    if drone_tag is None:
        return (f"{tag}: mabur has no v0.{minor}.* release, so no drone pairs with "
                f"this GS minor: tag mabur v0.{minor}.0 first.")
    if changes:
        return (f"{tag}: the contract at the pin ({pin_sha[:8]}) differs from drone "
                f"{drone_tag} ({'; '.join(changes)}). A GS v0.{minor}.* must pair "
                f"with drone v0.{minor}.*: tag the next mabur minor first, then the "
                f"GS with the same minor.")
    above = [t for t in ground_tags if TAG_RE.match(t) and _key(t) >= _key(tag)]
    if above:
        highest = max(above, key=_key)
        return f"{tag} is not above {highest}; releases only move forward."
    return None


def changelog(repo, sha, cap=50):
    """First-parent history since the previous v* tag, as "- text" lines, newest first.

    A GitHub merge commit reads as its PR title (the body's first line) plus
    the PR number; anything else reads as its subject.
    """
    prev = _git(repo, "describe", "--tags", "--abbrev=0", "--match", "v*", f"{sha}^",
                check=False)
    rng = f"{prev.stdout.strip()}..{sha}" if prev.returncode == 0 else sha
    log = _git(repo, "log", "--first-parent", "--format=%s%x00%b%x1e", rng).stdout
    lines = []
    for rec in log.split("\x1e"):
        if not rec.strip():
            continue
        subject, _, body = rec.partition("\x00")
        subject = subject.strip()
        m = re.match(r"Merge pull request #(\d+) from ", subject)
        if m:
            title = next((l.strip() for l in body.splitlines() if l.strip()), subject)
            lines.append(f"- {title} (#{m.group(1)})")
        else:
            lines.append(f"- {subject}")
    if not lines:
        return ["- No changes"]
    if len(lines) > cap:
        lines = lines[:cap] + [f"- \u2026 and {len(lines) - cap} more"]
    return lines


def read_changelog(repo, ref):
    """CHANGELOG.md as committed at `ref`, or None when that commit has none."""
    r = _git(repo, "show", f"{ref}:CHANGELOG.md", check=False)
    return r.stdout if r.returncode == 0 else None


def changelog_section(text, version):
    """The body of CHANGELOG.md's `## <version>` section, or None.

    The heading is `## <version>` alone or followed by a space (a date, say);
    the section ends at the next `## ` line.
    """
    if text is None:
        return None
    out = None
    for line in text.splitlines():
        line = line.rstrip("\r")
        if out is None:
            if line == f"## {version}" or line.startswith(f"## {version} "):
                out = []
        elif line.startswith("## "):
            break
        else:
            out.append(line)
    return None if out is None else "\n".join(out).strip("\n")


def short_changes(section):
    """The section's `**Changes**` block as "- text" lines, read the way the GS
    menu reads a release body: after the `**Changes**` line, up to the first
    empty line, `- ` lines only."""
    out, in_block = [], False
    for line in (section or "").split("\n"):
        line = line.rstrip("\r")
        if not in_block:
            in_block = line == "**Changes**"
        elif not line:
            break
        elif line.startswith("- "):
            out.append(line)
    return out


def version_file(version, board, drone):
    """The VERSION file shipped in an upgrade package."""
    return f"version={version}\nboard={board}\ndrone={drone or ''}\n"


def package_changelog(section, fallback):
    """The upgrade package's CHANGELOG: the section's short list, else `fallback`."""
    return "\n".join(short_changes(section) or fallback) + "\n"


def changelog_error(section, tag):
    """Why `tag`'s CHANGELOG.md section must not be released as written, or None.

    A `**Changes**` line with no `- ` line right under it reads as an empty
    list in the GS menu online; a `## ` heading inside a section ends it
    early, leaving it empty.
    """
    if section == "":
        return (f"the ## {tag} section in CHANGELOG.md is empty: a `## ` line inside "
                f"it ends it; use `###` headings inside a section")
    lines = [l.rstrip("\r") for l in (section or "").split("\n")]
    if "**Changes**" in lines and not short_changes(section):
        return (f"the ## {tag} section in CHANGELOG.md has a **Changes** line but no "
                f"`- ` line right under it (no blank line, `- ` bullets only)")
    return None


def changelog_warning(section, tag):
    """Why `tag`'s release would fall back to the commit list, or None."""
    if section is None:
        return (f"CHANGELOG.md at {tag} has no ## {tag} section; "
                f"the release falls back to the commit list")
    if not short_changes(section):
        return (f"the ## {tag} section in CHANGELOG.md has no **Changes** block; "
                f"the GS menu falls back to the commit list")
    return None


def notes(version, sha, pin_sha, paired_tag, contract, infos, files, changes, section=None):
    """The release body, as markdown: the CHANGELOG.md section (if any), then the
    generated part. The commit list stands in as **Changes** only when the
    section has no **Changes** block of its own: the GS menu reads the first."""
    caps = " ".join(k.replace("CAP_", "")
                    for k in sorted(contract["caps"], key=contract["caps"].get))
    wire = (f"RC_VERSION {contract['rc_version']}, caps {caps}, "
            f"{len(contract['params'])} drone parameter rows")
    lines = [f"mabur-ground {version} (commit `{sha[:8]}`)", ""]
    if paired_tag:
        lines.append(f"**Pairs with drone {paired_tag}** (wire contract {wire}).")
    else:
        lines.append(f"**Pin contract matches no drone release yet** ({wire}).")
    lines += ["", "**Built from**", f"- mabur-ground `{sha}`", f"- mabur `{pin_sha}`"]
    for info in infos:
        lines.append(f"- {info.get('board', '?')}: devourer `{info.get('devourer', 'unknown')}`, "
                     f"Buildroot {info.get('buildroot', 'unknown')}, "
                     f"kernel `{info.get('kernel', 'unknown')}` "
                     f"(sha256 `{info.get('kernel_sha256', 'unknown')}`)")
    if not short_changes(section):
        lines += ["", "**Changes**", *changes]
    lines += ["", "| file | md5 |", "|---|---|"]
    lines += [f"| `{name}` | `{md5}` |" for name, md5 in sorted(files.items())]
    body = "\n".join(lines) + "\n"
    return f"{section}\n\n---\n\n{body}" if section else body


def extract_sidequest_token(raw):
    """Extract the bare SideQuest webhook token from a token or sdq.st URL."""
    s = (raw or "").strip().rstrip("/")
    if "/" in s:
        s = s.rsplit("/", 1)[-1]
    if (not s or s in ("release-webhook", "version-webhook")
            or any(ch.isspace() for ch in s) or "?" in s or "#" in s):
        raise ValueError("invalid SideQuest webhook token")
    return s


def sidequest_request(version_code, apk_url, raw_token):
    """Build (url, json_bytes) for SideQuest's version-webhook endpoint."""
    if not isinstance(version_code, int) or isinstance(version_code, bool) or version_code <= 0:
        raise ValueError(f"version_code must be a positive integer, got {version_code!r}")
    apk_url = (apk_url or "").strip()
    if (not apk_url.startswith("https://")
            or not apk_url.endswith(".apk")
            or any(ch.isspace() for ch in apk_url)):
        raise ValueError(f"apk_url must be an https:// URL ending in .apk, got {apk_url!r}")
    token = extract_sidequest_token(raw_token)
    url = SIDEQUEST_VERSION_WEBHOOK.format(version_code=version_code, token=token)
    body = json.dumps({"url": apk_url}).encode("utf-8")
    return url, body


def _redact(text, *secrets):
    out = str(text)
    for sec in secrets:
        if sec:
            out = out.replace(sec, "<redacted>")
    return out


def notify_sidequest(version_code, apk_url, raw_token, *, dry_run=False,
                     opener=urllib.request.urlopen, timeout=30):
    """POST an APK release update to SideQuest's version-webhook endpoint."""
    url, body = sidequest_request(version_code, apk_url, raw_token)
    token = extract_sidequest_token(raw_token)
    if dry_run:
        return 0
    req = urllib.request.Request(
        url,
        data=body,
        headers={
            "Content-Type": "application/json",
            "User-Agent": "mabur-ground-release",
        },
        method="POST",
    )
    try:
        with opener(req, timeout=timeout) as resp:
            status = resp.status if hasattr(resp, "status") else resp.getcode()
    except urllib.error.HTTPError as e:
        detail = ""
        try:
            detail = e.read().decode("utf-8", errors="replace").strip()[:200]
        except Exception:
            detail = ""
        msg = f"SideQuest webhook failed with HTTP {e.code}"
        if detail:
            msg += f": {detail}"
        raise RuntimeError(_redact(msg, token, raw_token)) from None
    except urllib.error.URLError as e:
        raise RuntimeError(_redact(f"SideQuest webhook request failed: {e.reason}",
                                   token, raw_token)) from None
    if not (200 <= status < 300):
        raise RuntimeError(_redact(f"SideQuest webhook returned HTTP {status}",
                                   token, raw_token))
    return status


def _read_info(path):
    info = {}
    with open(path) as f:
        for line in f:
            if "=" in line:
                k, v = line.strip().split("=", 1)
                info[k] = v
    return info


def _md5s(directory):
    out = {}
    for name in sorted(os.listdir(directory)):
        p = os.path.join(directory, name)
        if os.path.isfile(p) and not name.endswith(".txt"):
            h = hashlib.md5()
            with open(p, "rb") as f:
                for chunk in iter(lambda: f.read(1 << 20), b""):
                    h.update(chunk)
            out[name] = h.hexdigest()
    return out


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--mabur", default="third_party/mabur")
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("pin-check")
    p.add_argument("--ref", default="HEAD")
    d = sub.add_parser("drone-pair")
    d.add_argument("--ref", default="HEAD")
    k = sub.add_parser("check")
    k.add_argument("tag")
    n = sub.add_parser("notes")
    n.add_argument("--version", required=True)
    n.add_argument("--sha", required=True)
    n.add_argument("--build-info", action="append", default=[])
    n.add_argument("--files", required=True)
    m = sub.add_parser("package-meta")
    m.add_argument("--version", required=True)
    m.add_argument("--sha", required=True)
    m.add_argument("--board", required=True)
    m.add_argument("--out", required=True)
    sq = sub.add_parser("sidequest")
    sq.add_argument("--version-code", type=int, required=True)
    sq.add_argument("--apk-url", required=True)
    sq_tok = sq.add_mutually_exclusive_group(required=True)
    sq_tok.add_argument("--token")
    sq_tok.add_argument("--token-env")
    sq.add_argument("--dry-run", action="store_true")
    a = ap.parse_args(argv)

    if a.cmd == "sidequest":
        if a.token_env is not None:
            raw_token = os.environ.get(a.token_env, "")
            if not raw_token:
                print(f"error: environment variable {a.token_env} is unset or empty",
                      file=sys.stderr)
                return 1
        else:
            raw_token = a.token
        try:
            status = notify_sidequest(a.version_code, a.apk_url, raw_token, dry_run=a.dry_run)
        except (ValueError, RuntimeError) as e:
            print(f"error: {e}", file=sys.stderr)
            return 1
        if a.dry_run:
            print(f"dry-run: POST https://sdq.st/version-webhook/{a.version_code}/<redacted>"
                  f" -> {a.apk_url}")
        else:
            print(f"sidequest: updated versionCode {a.version_code} -> {a.apk_url}"
                  f" (HTTP {status})")
        return 0

    if a.cmd == "pin-check":
        sha = pin(a.ref)
        if not pin_on_master(a.mabur, sha):
            print(f"error: {a.ref} pins mabur {sha[:8]}, which is not on mabur master",
                  file=sys.stderr)
            return 1
        print(f"pin {sha[:8]} is on mabur master")
        return 0
    if a.cmd == "drone-pair":
        sha = pin(a.ref)
        if not _drone_tags(a.mabur) or _git(a.mabur, "cat-file", "-e", sha + "^{commit}",
                                            check=False).returncode:
            print("error: cannot compute the drone pairing (no v* tags, or the pin commit "
                  "is missing); run: git -C third_party/mabur fetch --tags --force origin "
                  "'+refs/heads/master:refs/remotes/origin/master'", file=sys.stderr)
            return 1
        print(paired_drone_tag(a.mabur, contract_in(a.mabur, sha)) or "")
        return 0
    if a.cmd == "check":
        m = TAG_RE.match(a.tag)
        sha = pin(a.tag) if m else ""
        ok = bool(m) and pin_on_master(a.mabur, sha)
        drone = drone_tag_for(a.mabur, int(m.group(2))) if m else None
        changes = []
        if m and drone:
            changes = load_mabur(a.mabur).diff(contract_in(a.mabur, drone),
                                               contract_in(a.mabur, sha))
        ground = [t for t in _git(".", "tag", "--list", "v*").stdout.split() if t != a.tag]
        err = check_tag(a.tag, ground, sha, ok, drone, changes)
        if err:
            print("error: " + err, file=sys.stderr)
            return 1
        section = changelog_section(read_changelog(".", a.tag), a.tag)
        bad = changelog_error(section, a.tag)
        if bad:
            print("error: " + bad, file=sys.stderr)
            return 1
        print(f"{a.tag}: ok (pin {sha[:8]} on mabur master; contract of {drone})")
        warn = changelog_warning(section, a.tag)
        if warn:
            print("warning: " + warn, file=sys.stderr)
        return 0
    sha_pin = pin(a.sha)
    contract = contract_in(a.mabur, sha_pin)
    section = changelog_section(read_changelog(".", a.sha), a.version)
    if a.cmd == "package-meta":
        drone = paired_drone_tag(a.mabur, contract)
        os.makedirs(a.out, exist_ok=True)
        with open(os.path.join(a.out, "VERSION"), "w", encoding="utf-8") as f:
            f.write(version_file(a.version, a.board, drone))
        with open(os.path.join(a.out, "CHANGELOG"), "w", encoding="utf-8") as f:
            f.write(package_changelog(section, changelog(".", a.sha)))
        return 0
    sys.stdout.write(notes(a.version, a.sha, sha_pin, paired_drone_tag(a.mabur, contract),
                           contract, [_read_info(f) for f in a.build_info], _md5s(a.files),
                           changelog(".", a.sha), section))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
