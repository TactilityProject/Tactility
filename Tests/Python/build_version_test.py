"""Tests of the app catalog that Buildscripts/build_version.py picks for a local build. Run: python -m unittest Tests/Python/build_version_test.py"""

import os
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "Buildscripts"))

from build_version import read_build_catalog, read_build_version, read_sdk_version


class BuildCatalogTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = directory.name
        self.git("init", "-q", "-b", "main")
        self.commit("start")

    def git(self, *arguments):
        identity = ["-c", "user.name=Test", "-c", "user.email=test@example.com", "-c", "commit.gpgsign=false", "-c", "core.hooksPath=/dev/null"]
        subprocess.run(["git", *identity, *arguments], cwd=self.root, check=True, capture_output=True)

    def commit(self, message):
        self.git("commit", "-q", "--allow-empty", "-m", message)

    def merge(self, target, source):
        self.git("checkout", "-q", target)
        self.git("merge", "-q", "--no-ff", "-m", f"Merge {source} into {target}", source)

    def make_release_branches(self):
        """stable and beta were promoted from main, and each branch has a commit of its own"""
        for branch in ("beta", "stable"):
            self.git("branch", branch)
        for source, target in (("main", "beta"), ("beta", "stable")):
            self.git("checkout", "-q", source)
            self.commit(f"change on {source}")
            self.merge(target, source)
        self.commit("fix on stable")
        self.git("checkout", "-q", "beta")
        self.commit("fix on beta")
        self.git("checkout", "-q", "main")
        self.commit("next change on main")

    def publish(self):
        """Makes the refs of origin equal to the local branches"""
        for branch in ("main", "beta", "stable"):
            self.git("update-ref", f"refs/remotes/origin/{branch}", branch)

    def start_branch(self, parent):
        self.git("checkout", "-q", "-b", f"fix/{parent}", parent)
        self.commit("work")

    def test_branch_gets_the_catalog_of_its_parent(self):
        self.make_release_branches()
        self.publish()
        for parent, catalog in (("main", "develop"), ("beta", "beta"), ("stable", "stable")):
            self.start_branch(parent)
            self.assertEqual(read_build_catalog(self.root), catalog)

    def test_merges_between_the_release_branches_do_not_change_the_parent(self):
        self.make_release_branches()
        for parent in ("main", "beta", "stable"):
            self.start_branch(parent)
        self.merge("beta", "stable")
        self.merge("main", "beta")
        self.commit("later change on main")
        self.merge("beta", "main")
        self.publish()
        for parent, catalog in (("main", "develop"), ("beta", "beta"), ("stable", "stable")):
            self.git("checkout", "-q", f"fix/{parent}")
            self.assertEqual(read_build_catalog(self.root), catalog)

    def test_merging_main_into_a_branch_does_not_change_its_parent(self):
        self.make_release_branches()
        self.publish()
        self.start_branch("beta")
        self.merge("fix/beta", "main")
        self.assertEqual(read_build_catalog(self.root), "beta")

    def test_release_branch_without_a_remote(self):
        for branch in ("beta", "stable"):
            self.git("checkout", "-q", "-b", branch)
            self.assertEqual(read_build_catalog(self.root), branch)
        self.git("checkout", "-q", "-b", "other")
        self.assertEqual(read_build_catalog(self.root), "develop")

    def test_file_overrides_the_branch(self):
        with open(os.path.join(self.root, "build-catalog.txt"), "w", encoding="utf-8") as file:
            file.write("beta\n")
        self.assertEqual(read_build_catalog(self.root), "beta")

    def test_folder_without_git(self):
        with tempfile.TemporaryDirectory() as directory:
            self.assertEqual(read_build_catalog(directory), "develop")

    def test_local_versions(self):
        with open(os.path.join(self.root, "version.txt"), "w", encoding="utf-8") as file:
            file.write("1.2.3\n")
        self.assertEqual(read_build_version(self.root), "1.2.3-snapshot")
        self.assertEqual(read_sdk_version(self.root), "1.2.3-dev")


if __name__ == "__main__":
    unittest.main()
