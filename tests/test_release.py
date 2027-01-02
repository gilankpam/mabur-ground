#!/usr/bin/env python3
"""tools/release.py: the pin rule and the GS version rule.

check_tag is pure. The git-backed helpers run against a throwaway mabur
repo built here, carrying the build's mabur's own tools/release.py so the
contract is read by mabur's code, exactly as on a real check.
"""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
import unittest.mock

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
# The mabur checkout the build uses (ctest passes CMake's MABUR_DIR): mabur's
# CI builds this repo against its own tree with the submodule left empty.
MABUR = os.environ.get("MABUR_DIR") or os.path.join(ROOT, "third_party", "mabur")
sys.path.insert(0, os.path.join(ROOT, "tools"))
import release  # noqa: E402

PIN = "a" * 40

RC_PROTO = """
constexpr uint8_t RC_VERSION = {rc};
constexpr uint16_t CAP_FRAME_WIRE = 0x0001;
"""
PARAMS = """
static const ParamRow kTable[] = {
    {"RADIO_LDPC", ParamType::kBool, "radio", "ldpc"},
};
"""


def git(repo, *args):
    return subprocess.run(["git", "-C", repo, *args], check=True,
                          capture_output=True, text=True).stdout.strip()


def commit_contract(repo, rc, msg):
    inc = os.path.join(repo, "common", "include", "mabur")
    os.makedirs(inc, exist_ok=True)
    with open(os.path.join(inc, "rc_proto.h"), "w") as f:
        f.write(RC_PROTO.format(rc=rc))
    with open(os.path.join(inc, "config_params.h"), "w") as f:
        f.write(PARAMS)
    with open(os.path.join(repo, "log.txt"), "a") as f:
        f.write(msg + "\n")
    git(repo, "add", "-A")
    git(repo, "commit", "-q", "-m", msg)
    return git(repo, "rev-parse", "HEAD")


class CheckTag(unittest.TestCase):
    def test_tag_format(self):
        self.assertIn("vMAJOR.MINOR.PATCH",
                      release.check_tag("0.1.0", [], PIN, True, "v0.1.0", []))

    def test_pin_off_master_names_the_pin(self):
        err = release.check_tag("v0.1.0", [], PIN, False, "v0.1.0", [])
        self.assertIn("not on mabur master", err)
        self.assertIn("aaaaaaaa", err)

    def test_minor_without_a_drone_release(self):
        self.assertIn("tag mabur v0.2.0 first",
                      release.check_tag("v0.2.0", [], PIN, True, None, []))

    def test_contract_differs_from_the_drone_release(self):
        err = release.check_tag("v0.1.1", ["v0.1.0"], PIN, True, "v0.1.0",
                                ["RC_VERSION 18 -> 19"])
        self.assertIn("RC_VERSION 18 -> 19", err)
        self.assertIn("v0.1.0", err)

    def test_tag_not_above_existing(self):
        self.assertIn("not above v0.1.1",
                      release.check_tag("v0.1.1", ["v0.1.0", "v0.1.1"], PIN, True,
                                        "v0.1.0", []))
        self.assertIn("not above v0.1.10",
                      release.check_tag("v0.1.9", ["v0.1.10"], PIN, True, "v0.1.0", []))

    def test_ok(self):
        self.assertIsNone(release.check_tag("v0.1.0", [], PIN, True, "v0.1.0", []))
        self.assertIsNone(release.check_tag("v0.2.0", ["v0.1.3"], PIN, True, "v0.2.1", []))


class MaburRepo(unittest.TestCase):
    """c1 (RC 18, v0.1.0) -- c3 (RC 18, v0.1.1) on master; c2 (RC 19) on a side branch."""

    @classmethod
    def setUpClass(cls):
        cls.repo = tempfile.mkdtemp()
        git(cls.repo, "init", "-q", "-b", "master")
        git(cls.repo, "config", "user.email", "t@example.com")
        git(cls.repo, "config", "user.name", "t")
        os.makedirs(os.path.join(cls.repo, "tools"))
        shutil.copy(os.path.join(MABUR, "tools", "release.py"),
                    os.path.join(cls.repo, "tools", "release.py"))
        cls.c1 = commit_contract(cls.repo, 18, "c1")
        git(cls.repo, "tag", "v0.1.0")
        git(cls.repo, "switch", "-q", "-c", "side")
        cls.c2 = commit_contract(cls.repo, 19, "c2")
        git(cls.repo, "switch", "-q", "master")
        cls.c3 = commit_contract(cls.repo, 18, "c3")
        git(cls.repo, "tag", "v0.1.1")

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.repo)

    def test_pin_on_master(self):
        self.assertTrue(release.pin_on_master(self.repo, self.c1, "master"))
        self.assertFalse(release.pin_on_master(self.repo, self.c2, "master"))

    def test_drone_tag_for(self):
        self.assertEqual(release.drone_tag_for(self.repo, 1), "v0.1.1")
        self.assertIsNone(release.drone_tag_for(self.repo, 2))

    def test_contract_in(self):
        self.assertEqual(release.contract_in(self.repo, self.c2)["rc_version"], 19)
        self.assertEqual(release.contract_in(self.repo, "v0.1.0")["rc_version"], 18)

    def test_paired_drone_tag(self):
        self.assertEqual(release.paired_drone_tag(self.repo, release.contract_in(self.repo, self.c1)),
                         "v0.1.1")
        self.assertIsNone(release.paired_drone_tag(self.repo, release.contract_in(self.repo, self.c2)))

    def drone_pair(self, ref, mabur=None):
        import io
        from contextlib import redirect_stdout, redirect_stderr
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err), \
                unittest.mock.patch.object(release, "pin", lambda r: r):
            rc = release.main(["--mabur", mabur or self.repo, "drone-pair", "--ref", ref])
        return rc, out.getvalue(), err.getvalue()

    def test_drone_pair_prints_the_paired_tag(self):
        self.assertEqual(self.drone_pair(self.c1)[:2], (0, "v0.1.1\n"))

    def test_drone_pair_empty_when_no_release_matches(self):
        self.assertEqual(self.drone_pair(self.c2)[:2], (0, "\n"))

    def test_drone_pair_fails_without_tags(self):
        bare = tempfile.mkdtemp()
        try:
            git(bare, "init", "-q", "-b", "master")
            git(bare, "config", "user.email", "t@example.com")
            git(bare, "config", "user.name", "t")
            shutil.copytree(os.path.join(self.repo, "tools"), os.path.join(bare, "tools"))
            sha = commit_contract(bare, 18, "x")
            rc, out, err = self.drone_pair(sha, bare)
        finally:
            shutil.rmtree(bare)
        self.assertEqual(rc, 1)
        self.assertIn("fetch --tags", err)

    def test_contract_change_reaches_check_tag(self):
        m = release.load_mabur(self.repo)
        changes = m.diff(release.contract_in(self.repo, "v0.1.1"),
                         release.contract_in(self.repo, self.c2))
        err = release.check_tag("v0.1.2", ["v0.1.1"], self.c2, False, "v0.1.1", changes)
        self.assertIn("not on mabur master", err)
        err = release.check_tag("v0.1.2", ["v0.1.1"], self.c2, True, "v0.1.1", changes)
        self.assertIn("RC_VERSION 18 -> 19", err)


class Notes(unittest.TestCase):
    CONTRACT = {"rc_version": 18, "caps": {"CAP_FRAME_WIRE": 1}, "params": ["RADIO_LDPC"]}

    def test_paired(self):
        body = release.notes("v0.1.0", "b" * 40, PIN, "v0.1.0", self.CONTRACT,
                             [{"board": "radxa_zero3", "devourer": "d" * 40,
                               "buildroot": "2025.08.1", "kernel": "k.tar.gz",
                               "kernel_sha256": "e" * 64}],
                             {"x.img": "f" * 32}, ["- fix: x"])
        self.assertIn("mabur-ground v0.1.0 (commit `bbbbbbbb`)", body)
        self.assertIn("Pairs with drone v0.1.0", body)
        self.assertIn("RC_VERSION 18", body)
        self.assertIn("radxa_zero3", body)
        self.assertIn("`x.img`", body)

    def test_notes_changes_section(self):
        body = release.notes("v0.1.0", "b" * 40, PIN, "v0.1.0", self.CONTRACT,
                             [{"board": "radxa_zero3"}], {"x.img": "f" * 32}, ["- fix: x"])
        self.assertIn("\n**Changes**\n- fix: x\n", body)
        self.assertLess(body.index("radxa_zero3"), body.index("**Changes**"))
        self.assertLess(body.index("**Changes**"), body.index("| file | md5 |"))

    def test_section_on_top_replaces_commit_list(self):
        sec = "Full notes.\n\n**Changes**\n- Short one"
        body = release.notes("v0.4.0", "b" * 40, PIN, "v0.4.0", self.CONTRACT,
                             [{"board": "radxa_zero3"}], {}, ["- commit x"], section=sec)
        self.assertTrue(body.startswith("Full notes."))
        self.assertLess(body.index("---"), body.index("mabur-ground v0.4.0"))
        self.assertEqual(body.count("**Changes**"), 1)
        self.assertNotIn("commit x", body)

    def test_section_without_block_keeps_commit_list(self):
        body = release.notes("v0.4.0", "b" * 40, PIN, "v0.4.0", self.CONTRACT,
                             [], {}, ["- commit x"], section="Only prose.")
        self.assertTrue(body.startswith("Only prose."))
        self.assertIn("\n**Changes**\n- commit x\n", body)

    def test_unpaired(self):
        body = release.notes("snapshot-bbbbbbbb", "b" * 40, PIN, None, self.CONTRACT, [], {}, [])
        self.assertIn("matches no drone release yet", body)


class Changelog(unittest.TestCase):
    def setUp(self):
        self.repo = tempfile.mkdtemp()
        git(self.repo, "init", "-q", "-b", "master")
        git(self.repo, "config", "user.email", "t@example.com")
        git(self.repo, "config", "user.name", "t")
        self.n = 0

    def tearDown(self):
        shutil.rmtree(self.repo)

    def commit(self, msg):
        self.n += 1
        git(self.repo, "commit", "-q", "--allow-empty", "-m", msg)

    def head(self):
        return git(self.repo, "rev-parse", "HEAD")

    def test_changelog_since_previous_tag(self):
        self.commit("old")
        git(self.repo, "tag", "v0.1.0")
        self.commit("fix: x")
        git(self.repo, "switch", "-q", "-c", "feat")
        self.commit("inner")
        git(self.repo, "switch", "-q", "master")
        git(self.repo, "merge", "-q", "--no-ff", "feat", "-m",
            "Merge pull request #5 from a/b", "-m", "Wire the buttons")
        self.assertEqual(release.changelog(self.repo, self.head()),
                         ["- Wire the buttons (#5)", "- fix: x"])

    def test_changelog_excludes_own_tag(self):
        self.commit("old")
        git(self.repo, "tag", "v0.1.0")
        self.commit("a")
        self.commit("b")
        git(self.repo, "tag", "v0.2.0")
        self.assertEqual(release.changelog(self.repo, self.head()), ["- b", "- a"])

    def test_changelog_empty(self):
        # No real history yields an empty range (the walk starts at sha^), so
        # stub git to return one.
        class R:
            returncode, stdout = 0, ""
        orig = release._git
        release._git = lambda *a, **k: R()
        try:
            self.assertEqual(release.changelog(self.repo, "HEAD"), ["- No changes"])
        finally:
            release._git = orig

    def test_changelog_cap(self):
        for i in range(60):
            self.commit(f"c{i}")
        out = release.changelog(self.repo, self.head())
        self.assertEqual(len(out), 51)
        self.assertEqual(out[-1], "- \u2026 and 10 more")


LOG = ("# Changelog\n\nintro\n\n"
       "## v0.4.0 (2026-12-05)\n\nFull notes.\n\n### Fixes\n- long fix\n\n"
       "**Changes**\n- Short one\n- Short two\n\nafter\n\n"
       "## v0.3.1\n\nold\n")


def empty_repo():
    repo = tempfile.mkdtemp()
    git(repo, "init", "-q", "-b", "master")
    git(repo, "config", "user.email", "t@example.com")
    git(repo, "config", "user.name", "t")
    return repo


class ChangelogFile(unittest.TestCase):
    def test_section_heading_rules(self):
        s = release.changelog_section(LOG, "v0.4.0")
        self.assertTrue(s.startswith("Full notes."))
        self.assertTrue(s.endswith("after"))
        self.assertIsNone(release.changelog_section(LOG.replace("v0.4.0 (", "v0.4.01 ("), "v0.4.0"))
        self.assertIsNone(release.changelog_section(LOG, "v0.4.1"))
        self.assertIsNone(release.changelog_section(LOG, "snapshot-abcdef12"))
        self.assertIsNone(release.changelog_section(None, "v0.4.0"))

    def test_section_runs_to_eof(self):
        self.assertEqual(release.changelog_section(LOG, "v0.3.1"), "old")

    def test_short_changes(self):
        s = release.changelog_section(LOG, "v0.4.0")
        self.assertEqual(release.short_changes(s), ["- Short one", "- Short two"])
        self.assertEqual(release.short_changes("no block"), [])
        self.assertEqual(release.short_changes(None), [])

    def test_short_changes_needs_dash_lines(self):
        self.assertEqual(release.short_changes("**Changes**\n* a\n* b\n"), [])
        self.assertEqual(release.short_changes("**Changes**\n\n- a\n"), [])

    def test_short_changes_crlf(self):
        self.assertEqual(release.short_changes("**Changes**\r\n- a\r\n\r\n- b\r\n"), ["- a"])

    def test_read_changelog(self):
        repo = empty_repo()
        self.addCleanup(shutil.rmtree, repo)
        with open(os.path.join(repo, "CHANGELOG.md"), "w") as f:
            f.write(LOG)
        git(repo, "add", "-A")
        git(repo, "commit", "-q", "-m", "c")
        self.assertEqual(release.read_changelog(repo, "HEAD"), LOG)

    def test_read_changelog_missing_file(self):
        repo = empty_repo()
        self.addCleanup(shutil.rmtree, repo)
        git(repo, "commit", "-q", "--allow-empty", "-m", "c")
        self.assertIsNone(release.read_changelog(repo, "HEAD"))


class PackageChangelog(unittest.TestCase):
    def test_short_list_wins(self):
        self.assertEqual(release.package_changelog("**Changes**\n- a", ["- c"]), "- a\n")

    def test_fallback(self):
        self.assertEqual(release.package_changelog(None, ["- c"]), "- c\n")

    def test_error_malformed_block(self):
        for sec in ("Prose\n\n**Changes**\n\n- a", "**Changes**\n* a"):
            self.assertIn("**Changes** line but no", release.changelog_error(sec, "v0.4.0"))

    def test_error_empty_section(self):
        self.assertIn("is empty", release.changelog_error("", "v0.4.0"))

    def test_error_none_for_good_or_missing(self):
        for sec in (None, "prose only", "**Changes**\n- a"):
            self.assertIsNone(release.changelog_error(sec, "v0.4.0"))

    def test_warning(self):
        self.assertIsNone(release.changelog_warning("**Changes**\n- a", "v0.4.0"))
        self.assertIn("no ## v0.4.0 section", release.changelog_warning(None, "v0.4.0"))
        self.assertIn("no **Changes** block", release.changelog_warning("prose", "v0.4.0"))


class VersionFile(unittest.TestCase):
    def test_version_file(self):
        self.assertEqual(release.version_file("v0.2.0", "radxa_zero3", "v0.2.0"),
                         "version=v0.2.0\nboard=radxa_zero3\ndrone=v0.2.0\n")
        self.assertIn("\ndrone=\n", release.version_file("v0.2.0", "radxa_zero3", None))


class SideQuest(unittest.TestCase):
    APK_URL = ("https://github.com/gilankpam/mabur-ground/releases/download/"
               "v0.4.2/mabur-ground-quest-v0.4.2.apk")
    TOKEN = "super-secret-sidequest-token"

    def test_extract_token(self):
        self.assertEqual(release.extract_sidequest_token(self.TOKEN), self.TOKEN)
        self.assertEqual(
            release.extract_sidequest_token(f"  https://sdq.st/release-webhook/{self.TOKEN}/  "),
            self.TOKEN,
        )
        self.assertEqual(
            release.extract_sidequest_token(f"https://sdq.st/version-webhook/123/{self.TOKEN}"),
            self.TOKEN,
        )
        for bad in ("", "   ", "https://sdq.st/release-webhook/", "has space",
                    f"{self.TOKEN}?foo=bar", f"{self.TOKEN}#frag"):
            with self.assertRaises(ValueError):
                release.extract_sidequest_token(bad)

    def test_sidequest_request_valid_and_invalid(self):
        url, body = release.sidequest_request(
            123, self.APK_URL, f"https://sdq.st/release-webhook/{self.TOKEN}"
        )
        self.assertEqual(url, f"https://sdq.st/version-webhook/123/{self.TOKEN}")
        self.assertEqual(body, f'{{"url": "{self.APK_URL}"}}'.encode("utf-8"))
        for bad_vc in (0, -5, True, False, "123"):
            with self.assertRaises(ValueError):
                release.sidequest_request(bad_vc, self.APK_URL, self.TOKEN)
        for bad_url in ("http://example.com/app.apk", "https://example.com/app.zip",
                        "https://example.com/app with space.apk", ""):
            with self.assertRaises(ValueError):
                release.sidequest_request(123, bad_url, self.TOKEN)

    def test_notify_sidequest_posts_json(self):
        import io
        seen = {}

        class FakeResp:
            status = 200

            def __enter__(self):
                return self

            def __exit__(self, *exc):
                return False

        def fake_open(req, timeout=30):
            seen["url"] = req.full_url
            seen["method"] = req.get_method()
            seen["data"] = req.data
            seen["content_type"] = req.get_header("Content-type")
            seen["user_agent"] = req.get_header("User-agent")
            seen["timeout"] = timeout
            return FakeResp()

        status = release.notify_sidequest(42, self.APK_URL, self.TOKEN, opener=fake_open)
        self.assertEqual(status, 200)
        self.assertEqual(seen["url"], f"https://sdq.st/version-webhook/42/{self.TOKEN}")
        self.assertEqual(seen["method"], "POST")
        self.assertEqual(seen["data"], f'{{"url": "{self.APK_URL}"}}'.encode("utf-8"))
        self.assertEqual(seen["content_type"], "application/json")
        self.assertEqual(seen["user_agent"], "mabur-ground-release")
        self.assertEqual(seen["timeout"], 30)

        # Dry run must not invoke opener.
        self.assertEqual(
            release.notify_sidequest(42, self.APK_URL, self.TOKEN, dry_run=True,
                                     opener=lambda *a, **k: (_ for _ in ()).throw(AssertionError("called"))),
            0,
        )

    def test_notify_sidequest_redacts_errors(self):
        import io
        import urllib.error

        def http_err(req, timeout=30):
            raise urllib.error.HTTPError(
                req.full_url, 403, "Forbidden", None,
                io.BytesIO(f"bad token {self.TOKEN}".encode("utf-8")),
            )

        with self.assertRaises(RuntimeError) as ctx:
            release.notify_sidequest(42, self.APK_URL, self.TOKEN, opener=http_err)
        self.assertIn("HTTP 403", str(ctx.exception))
        self.assertNotIn(self.TOKEN, str(ctx.exception))

        def url_err(req, timeout=30):
            raise urllib.error.URLError(f"unreachable {self.TOKEN}")

        with self.assertRaises(RuntimeError) as ctx:
            release.notify_sidequest(42, self.APK_URL, self.TOKEN, opener=url_err)
        self.assertNotIn(self.TOKEN, str(ctx.exception))

    def test_cli_sidequest(self):
        import io
        from contextlib import redirect_stdout, redirect_stderr

        out, err = io.StringIO(), io.StringIO()
        with unittest.mock.patch.dict(os.environ, {"SQ_TOK": f"https://sdq.st/release-webhook/{self.TOKEN}"}):
            with redirect_stdout(out), redirect_stderr(err):
                rc = release.main([
                    "sidequest", "--version-code", "99",
                    "--apk-url", self.APK_URL, "--token-env", "SQ_TOK", "--dry-run",
                ])
        self.assertEqual(rc, 0)
        self.assertIn("<redacted>", out.getvalue())
        self.assertNotIn(self.TOKEN, out.getvalue() + err.getvalue())

        out, err = io.StringIO(), io.StringIO()
        with unittest.mock.patch.dict(os.environ, {"SQ_TOK": self.TOKEN}), \
                unittest.mock.patch.object(release, "notify_sidequest", return_value=200) as m:
            with redirect_stdout(out), redirect_stderr(err):
                rc = release.main([
                    "sidequest", "--version-code", "99",
                    "--apk-url", self.APK_URL, "--token-env", "SQ_TOK",
                ])
        self.assertEqual(rc, 0)
        m.assert_called_once()
        self.assertIn("HTTP 200", out.getvalue())
        self.assertNotIn(self.TOKEN, out.getvalue() + err.getvalue())

        out, err = io.StringIO(), io.StringIO()
        with unittest.mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("SQ_TOK_MISSING", None)
            with redirect_stdout(out), redirect_stderr(err):
                rc = release.main([
                    "sidequest", "--version-code", "99",
                    "--apk-url", self.APK_URL, "--token-env", "SQ_TOK_MISSING",
                ])
        self.assertEqual(rc, 1)
        self.assertIn("SQ_TOK_MISSING", err.getvalue())


if __name__ == "__main__":
    unittest.main()
