import os
import subprocess
import tempfile
import unittest
from pathlib import Path

STORE = Path(__file__).resolve().parents[1] / "store.sh"


def git(folder, *args):
    identity = ("-c", "user.name=t", "-c", "user.email=t@example.com")
    done = subprocess.run(("git", "-C", str(folder), *identity, *args), check=True, capture_output=True, text=True)
    return done.stdout.strip()


class StoreTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.remote = self.root / "remote.git"
        subprocess.run(["git", "init", "-q", "--bare", "-b", "main", str(self.remote)], check=True)
        seed = self.clone("seed")
        git(seed, "commit", "-q", "--allow-empty", "-m", "start")
        git(seed, "push", "-q", "origin", "HEAD:main")

    def clone(self, name):
        subprocess.run(["git", "clone", "-q", str(self.remote), str(self.root / name)], check=True, capture_output=True)
        return self.root / name

    def store(self, folder):
        instant = self.root / "bin"
        instant.mkdir(exist_ok=True)
        (instant / "sleep").write_text("#!/bin/sh\n")
        (instant / "sleep").chmod(0o755)
        env = {**os.environ, "PATH": f"{instant}:{os.environ['PATH']}"}
        return subprocess.run(
            ["bash", str(STORE), str(folder), "PHP 8.5 night"], capture_output=True, text=True, env=env
        )

    def test_two_jobs_pushing_at_once_both_land(self):
        first, second = self.clone("first"), self.clone("second")
        (first / "a.json").write_text("a")
        (second / "b.json").write_text("b")
        for folder in (first, second):
            done = self.store(folder)
            self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(git(self.remote, "ls-tree", "--name-only", "main"), "a.json\nb.json")
        self.assertEqual(git(self.remote, "log", "-1", "--format=%an %s", "main"), "github-actions[bot] PHP 8.5 night")

    def test_conflicting_change_is_not_reported_as_stored(self):
        first, second = self.clone("first"), self.clone("second")
        for folder in (first, second):
            (folder / "a.json").write_text(folder.name)
        self.assertEqual(self.store(first).returncode, 0)
        done = self.store(second)
        self.assertEqual(done.returncode, 1)
        self.assertNotIn("pushed", done.stdout)
        self.assertEqual(git(self.remote, "show", "main:a.json"), "first")

    def test_nothing_changed_makes_no_commit(self):
        before = git(self.remote, "rev-parse", "main")
        self.assertEqual(self.store(self.clone("idle")).returncode, 0)
        self.assertEqual(git(self.remote, "rev-parse", "main"), before)

    def test_unreachable_remote_fails(self):
        folder = self.clone("cut")
        (folder / "a.json").write_text("a")
        git(folder, "remote", "set-url", "origin", str(self.root / "gone.git"))
        done = self.store(folder)
        self.assertEqual(done.returncode, 1)
        self.assertIn("could not push", done.stderr)


if __name__ == "__main__":
    unittest.main()
