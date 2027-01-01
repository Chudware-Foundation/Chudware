#!/usr/bin/env python3
"""Offline consumer-boundary smoke tests; no SDK builds or upstream execution.

Run: python3 -m unittest discover -s scripts -p test_native_input_pins.py
PowerShell cases run when powershell/pwsh is installed. All caches and any
harmless CMake markers stay inside disposable temporary directories.
"""

import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest
import zipfile

ROOT = Path(__file__).resolve().parents[1]
CMAKE = shutil.which("cmake")
POWERSHELL = shutil.which("powershell") or shutil.which("pwsh")


def cmake_quote(path):
    return '"' + Path(path).as_posix() + '"'


@unittest.skipUnless(CMAKE, "CMake is unavailable")
class NativeArchiveTests(unittest.TestCase):
    def run_cmake(self, directory, text):
        script = directory / "smoke.cmake"
        script.write_text(text, encoding="utf-8")
        return subprocess.run([CMAKE, "-P", str(script)], cwd=directory,
                              capture_output=True, text=True, timeout=30)

    def test_sdk_cached_archive_rejected_even_with_extracted_config(self):
        cases = [("ProvisionOCCT.cmake", "OCCT_ROOT", "occt-combined.zip",
                  "opencascade-7.9.3-vc14-64/cmake/OpenCASCADEConfig.cmake"),
                 ("ProvisionLib3mf.cmake", "LIB3MF_ROOT", "lib3mf-2.5.0-Windows.zip",
                  "lib3mf-2.5.0-Windows/include/Bindings/CppDynamic/lib3mf_dynamic.hpp")]
        for module, variable, archive_name, stale_name in cases:
            with self.subTest(module=module), tempfile.TemporaryDirectory() as work:
                directory = Path(work)
                stale = directory / stale_name
                stale.parent.mkdir(parents=True)
                marker = directory / "executed.marker"
                payload = f'file(WRITE {cmake_quote(marker)} "untrusted")\n'
                stale.write_text(payload, encoding="utf-8")
                with zipfile.ZipFile(directory / archive_name, "w") as archive:
                    archive.writestr(stale_name, payload)
                result = self.run_cmake(directory,
                    f'set(WIN32 TRUE)\nset(CMAKE_BINARY_DIR {cmake_quote(directory / "build")})\n'
                    f'set({variable} {cmake_quote(directory)})\n'
                    f'include({cmake_quote(ROOT / "core/cmake" / module)})\n')
                self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn("SHA-256 mismatch", result.stderr)
                self.assertFalse(marker.exists())
                self.assertFalse((directory / "build/authenticated-sdk").exists())

    def test_authenticated_archive_reconstructs_tree_and_rejects_changed_bytes(self):
        with tempfile.TemporaryDirectory() as work:
            directory = Path(work)
            archive_path = directory / "fixture.zip"
            destination = directory / "managed"
            with zipfile.ZipFile(archive_path, "w") as archive:
                archive.writestr("include/sdk.h", "reviewed inert fixture\n")
            expected = hashlib.sha256(archive_path.read_bytes()).hexdigest()
            script = (f'include({cmake_quote(ROOT / "core/cmake/AuthenticatedArchive.cmake")})\n'
                      f'chudware_authenticated_archive("https://invalid.invalid/never-download" '
                      f'{cmake_quote(archive_path)} "{expected}" {cmake_quote(destination)})\n')
            result = self.run_cmake(directory, script)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            header = destination / "include/sdk.h"
            self.assertEqual(header.read_text(), "reviewed inert fixture\n")
            header.write_text("tampered extracted tree")
            (destination / "extra.cmake").write_text("untrusted cache")
            result = self.run_cmake(directory, script)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(header.read_text(), "reviewed inert fixture\n")
            self.assertFalse((destination / "extra.cmake").exists())
            archive_path.write_bytes(b"tampered archive")
            result = self.run_cmake(directory, script)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("SHA-256 mismatch", result.stderr)
            self.assertEqual(header.read_text(), "reviewed inert fixture\n")

    def test_occt_extracts_the_sdk_and_all_staged_dependencies(self):
        with tempfile.TemporaryDirectory() as work:
            directory = Path(work)
            sdk = "opencascade-7.9.3-vc14-64"
            deps = "3rdparty-vc14-64"
            files = {
                f"{sdk}/cmake/OpenCASCADEConfig.cmake": 'set(OpenCASCADE_VERSION "7.9.3")\n',
                f"{sdk}/inc/nested/example.hxx": "header",
                f"{sdk}/win64/vc14/lib/TKernel.lib": "import library",
                f"{sdk}/win64/vc14/bin/TKernel.dll": "runtime",
                f"{deps}/openvr-1.14/bin/win64/openvr_api.dll": "runtime",
            }
            for name in ("jemalloc", "tbb", "freetype", "freeimage", "ffmpeg"):
                files[f"{deps}/{name}-vc14-64/bin/{name}.dll"] = "runtime"
            archive_path = directory / "occt-combined.zip"
            with zipfile.ZipFile(archive_path, "w") as archive:
                for path, content in files.items():
                    archive.writestr(path, content)
                archive.writestr(f"{deps}/vtk-9.4/include/unused.h", "unused")
                archive.writestr(f"{deps}/qt5.11/bin/unused.dll", "unused")

            # Exercise the production patterns with a pinned offline fixture.
            cmake = ROOT / "core/cmake"
            shutil.copy(cmake / "AuthenticatedArchive.cmake", directory)
            module = directory / "ProvisionOCCT.cmake"
            digest = hashlib.sha256(archive_path.read_bytes()).hexdigest()
            module.write_text(re.sub(r'"[0-9a-f]{64}"', f'"{digest}"',
                                     (cmake / module.name).read_text(encoding="utf-8")),
                              encoding="utf-8")
            install = directory / "authenticated-sdk/occt"
            install.mkdir(parents=True)
            (install / "stale.cmake").write_text("stale")
            result = self.run_cmake(directory,
                f'set(WIN32 TRUE)\nset(OCCT_ROOT {cmake_quote(directory)})\n'
                f'include({cmake_quote(module)})\n')
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual({f.relative_to(install).as_posix(): f.read_text()
                              for f in install.rglob("*") if f.is_file()}, files)

    def test_reviewed_local_sdk_override_is_explicit_and_not_a_release_bypass(self):
        with tempfile.TemporaryDirectory() as work:
            directory = Path(work)
            local_sdk = directory / "reviewed-local"
            config = local_sdk / "opencascade-7.9.3-vc14-64/cmake/OpenCASCADEConfig.cmake"
            config.parent.mkdir(parents=True)
            marker = directory / "local-source.marker"
            config.write_text(
                'set(OpenCASCADE_VERSION "7.9.3")\n'
                f'file(WRITE {cmake_quote(marker)} "reviewed local source")\n')
            script = (
                'unset(ENV{CI})\nunset(ENV{CHUDWARE_RELEASE_CHANNEL})\nset(WIN32 TRUE)\n'
                f'set(OCCT_LOCAL_SOURCE_DIR {cmake_quote(local_sdk)})\n'
                'set(CHUDWARE_DEVELOPER_BUILD FALSE)\n'
                f'include({cmake_quote(ROOT / "core/cmake/ProvisionOCCT.cmake")})\n')
            result = self.run_cmake(directory, script)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("development-only", result.stderr)
            self.assertFalse(marker.exists())
            result = self.run_cmake(directory, script.replace(
                "set(CHUDWARE_DEVELOPER_BUILD FALSE)", "set(CHUDWARE_DEVELOPER_BUILD TRUE)"))
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(marker.read_text(), "reviewed local source")

    @unittest.skipUnless(shutil.which("git"), "Git is unavailable")
    def test_pinned_checkout_with_long_cache_path(self):
        with tempfile.TemporaryDirectory() as work:
            directory = Path(work)
            source = directory / "source"
            source.mkdir()
            # The checkout adds a dependency name and full commit to the path.
            # Keep the upstream and final authenticated paths short.
            relative = Path("examples") / ("long_test_name_" * 6) / "results.txt"
            header = source / relative
            header.parent.mkdir(parents=True)
            header.write_bytes(b"fixture")
            def git(*args):
                return subprocess.run(["git", "-C", str(source), *args], check=True,
                                      capture_output=True, text=True, timeout=20).stdout.strip()
            git("init")
            git("add", ".")
            git("-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                "-c", "commit.gpgsign=false", "commit", "-m", "Dependency fixture")
            commit = git("rev-parse", "HEAD")
            cache = directory / ("build-" * 15)
            self.assertGreater(len(str(cache / f"fixture-git-{commit}" / relative)), 260)
            script = (f'include({cmake_quote(ROOT / "core/cmake/PinnedGitSource.cmake")})\n'
                      f'set(FETCHCONTENT_BASE_DIR {cmake_quote(cache)})\n'
                      f'chudware_populate_pinned_git(fixture {cmake_quote(source)} "{commit}")\n')
            result = self.run_cmake(directory, script)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            published = directory / "authenticated-source/fixture" / relative
            self.assertEqual(published.read_bytes(), header.read_bytes())

    def pinned_fixture(self, directory):
        """A two-commit upstream; returns both commits and the script that populates the second."""
        source = directory / "source"
        source.mkdir()
        def git(*args):
            return subprocess.run(["git", "-C", str(source), *args], check=True,
                                  capture_output=True, text=True, timeout=20).stdout.strip()
        git("init")
        commits = []
        for text in ("first", "second"):
            (source / "sample.h").write_text(text)
            git("add", ".")
            git("-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                "-c", "commit.gpgsign=false", "commit", "-m", text)
            commits.append(git("rev-parse", "HEAD"))
        script = (f'include({cmake_quote(ROOT / "core/cmake/PinnedGitSource.cmake")})\n'
                  f'set(FETCHCONTENT_BASE_DIR {cmake_quote(directory / "deps")})\n'
                  f'chudware_populate_pinned_git(fixture {cmake_quote(source)} "{commits[1]}")\n')
        return commits, script, directory / "deps" / f"fixture-git-{commits[1]}"

    @staticmethod
    def damage(clone):
        """Cut every stored object short, as a full disk or a killed fetch does."""
        for path in (clone / ".git/objects").rglob("*"):
            if path.is_file():
                path.chmod(0o644)
                path.write_bytes(path.read_bytes()[:10])

    @unittest.skipUnless(shutil.which("git"), "Git is unavailable")
    def test_damaged_clone_is_fetched_again_but_another_commit_is_rejected(self):
        with tempfile.TemporaryDirectory() as work:
            directory = Path(work)
            commits, script, clone = self.pinned_fixture(directory)
            published = directory / "authenticated-source/fixture/sample.h"
            self.assertEqual(self.run_cmake(directory, script).returncode, 0)
            self.damage(clone)
            published.unlink()
            result = self.run_cmake(directory, script)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("Discarding the damaged clone", result.stdout)
            self.assertEqual(published.read_text(), "second")
            # A clone that Git can read but that is not the pin is rejected and kept.
            clone.rename(directory / "damaged")  # Windows cannot delete Git's read-only objects
            subprocess.run(["git", "clone", "-q", str(directory / "source"), str(clone)], check=True, timeout=20)
            subprocess.run(["git", "-C", str(clone), "checkout", "-q", "--detach", commits[0]],
                           check=True, timeout=20)
            result = self.run_cmake(directory, script)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("Unverified Git source identity", result.stderr)
            self.assertEqual((clone / "sample.h").read_text(), "first")

    @unittest.skipUnless(shutil.which("git"), "Git is unavailable")
    def test_fetch_does_not_start_background_maintenance(self):
        # It repacks the clone while the configure checks it (`git fsck` exits 1).
        with tempfile.TemporaryDirectory() as work:
            directory = Path(work)
            _, script, _ = self.pinned_fixture(directory)
            trace = directory / "trace.txt"
            result = self.run_cmake(directory, f"set(ENV{{GIT_TRACE}} {cmake_quote(trace)})\n" + script)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("fetch --depth 1", trace.read_text())
            self.assertNotRegex(trace.read_text(), r"git (maintenance|gc|repack)")

    @unittest.skipUnless(shutil.which("git") and os.name == "posix", "Needs Git and a POSIX shell")
    def test_failed_or_damaged_fetch_is_repeated_at_most_three_times(self):
        for good_from, succeeds in ((3, True), (4, False)):
            with self.subTest(good_from=good_from), tempfile.TemporaryDirectory() as work:
                directory = Path(work)
                _, script, clone = self.pinned_fixture(directory)
                # The first fetch fails outright; later ones before `good_from` arrive damaged.
                wrapper = directory / "git-wrapper"
                wrapper.write_text(
                    f'#!/bin/sh\nreal={shutil.which("git")}\ncount={directory}/count\n'
                    'case " $* " in *" fetch "*) ;; *) exec "$real" "$@";; esac\n'
                    'echo x >> "$count"; n=$(wc -l < "$count")\n'
                    '[ "$n" -eq 1 ] && exit 128\n'
                    '"$real" "$@" || exit 1\n'
                    f'[ "$n" -ge {good_from} ] && exit 0\n'
                    'find "$3/.git/objects" -type f -exec chmod 644 {} + -exec truncate -s 10 {} +\n')
                wrapper.chmod(0o755)
                result = self.run_cmake(
                    directory, f'set(GIT_EXECUTABLE {cmake_quote(wrapper)} CACHE FILEPATH "")\n' + script)
                self.assertEqual((directory / "count").read_text().count("x"), 3)
                self.assertEqual(result.returncode == 0, succeeds, result.stdout + result.stderr)
                self.assertEqual(clone.exists(), succeeds)
                self.assertFalse(Path(f"{clone}.partial").exists())
                if not succeeds:
                    self.assertIn("Pinned Git fetch failed three times", result.stderr)

    @unittest.skipUnless(shutil.which("git"), "Git is unavailable")
    def test_git_source_requires_exact_clean_commit_before_cmake(self):
        with tempfile.TemporaryDirectory() as work:
            directory = Path(work)
            source = directory / "source"
            source.mkdir()
            marker = directory / "executed.marker"
            tracked = source / "CMakeLists.txt"
            tracked.write_text(f'file(WRITE {cmake_quote(marker)} "reviewed fixture")\n')
            header = source / "include" / "sample.h"
            header.parent.mkdir()
            header.write_text("static const int value = 1;\n")
            def git(*args):
                return subprocess.run(["git", "-c", "commit.gpgsign=false", "-C", str(source), *args],
                                      check=True, capture_output=True, text=True, timeout=20).stdout.strip()
            git("init")
            git("add", "CMakeLists.txt", "include/sample.h")
            git("-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                "commit", "-m", "Disposable inert source")
            commit = git("rev-parse", "HEAD")
            materialized = directory / "authenticated"
            script = (f'include({cmake_quote(ROOT / "core/cmake/PinnedGitSource.cmake")})\n'
                      f'chudware_materialize_pinned_git({cmake_quote(source)} "{commit}" '
                      f'{cmake_quote(materialized)})\n'
                      f'include({cmake_quote(materialized / "CMakeLists.txt")})\n')
            result = self.run_cmake(directory, script)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(marker.read_text(), "reviewed fixture")
            published = materialized / "include" / "sample.h"
            self.assertEqual(published.read_bytes(), header.read_bytes())
            # A warm configure must preserve timestamps of verified headers, but
            # repair a changed file even when its length and timestamp match.
            os.utime(published, (1000000000, 1000000000))
            stamp = published.stat().st_mtime_ns
            extra = published.with_name("extra.h")
            extra.write_text("not in the pinned export")
            result = self.run_cmake(directory, script)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertFalse(extra.exists())
            self.assertEqual(published.stat().st_mtime_ns, stamp)
            published.write_bytes(header.read_bytes().replace(b"1", b"2"))
            os.utime(published, ns=(stamp, stamp))
            result = self.run_cmake(directory, script)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(published.read_bytes(), header.read_bytes())
            marker.unlink()
            tracked.write_text(f'file(WRITE {cmake_quote(marker)} "untrusted source")\n')
            result = self.run_cmake(directory, script)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("Modified managed Git source rejected", result.stderr)
            self.assertFalse(marker.exists())
            wrong_identity = script.replace(commit, "0" * 40)
            result = self.run_cmake(directory, wrong_identity)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("Unverified Git source identity", result.stderr)
            self.assertFalse(marker.exists())
            tracked.write_text(f'file(WRITE {cmake_quote(marker)} "replacement source")\n')
            git("add", "CMakeLists.txt")
            git("-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                "commit", "-m", "Disposable replacement source")
            replacement = git("rev-parse", "HEAD")
            git("replace", commit, replacement)
            git("--no-replace-objects", "checkout", "--detach", commit)
            tracked.write_text(f'file(WRITE {cmake_quote(marker)} "replacement source")\n')
            result = self.run_cmake(directory, script)
            self.assertNotEqual(result.returncode, 0)
            self.assertFalse(marker.exists())


class PosixCefTests(unittest.TestCase):
    def test_tampered_and_absent_cache_refuse_offline_before_extraction(self):
        import platform
        flavor = {("Linux", "x86_64"): "linux64", ("Darwin", "arm64"): "macosarm64",
                  ("Darwin", "x86_64"): "macosx64"}.get((platform.system(), platform.machine()))
        if not flavor or not shutil.which("bash"):
            self.skipTest("No pinned CEF identity for this platform")
        with tempfile.TemporaryDirectory() as work:
            directory = Path(work)
            cache = directory / "cache"
            destination = directory / "destination"
            cache.mkdir()
            archive = cache / f"cef_binary_158.0.7+g8900448+chromium-158.0.8127.108_{flavor}_minimal.tar.bz2"
            archive.write_bytes(b"tampered cache")
            command = ["bash", str(ROOT / "scripts/fetch_cef_posix.sh"), "--offline",
                       "--cache-root", str(cache), "--destination-root", str(destination)]
            result = subprocess.run(command, capture_output=True, text=True, timeout=30)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("SHA-256 mismatch", result.stderr)
            self.assertFalse(destination.exists())
            archive.unlink()
            result = subprocess.run(command, capture_output=True, text=True, timeout=30)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("archive missing (offline)", result.stderr)
            self.assertFalse(destination.exists())


@unittest.skipUnless(POWERSHELL, "PowerShell is unavailable")
class PowerShellCefTests(unittest.TestCase):
    def test_cef_rejects_tampered_cache_without_touching_extracted_sdk(self):
        with tempfile.TemporaryDirectory() as work:
            directory = Path(work)
            (directory / "cef_binary_158.0.7_windows64_minimal.tar.bz2").write_bytes(b"tampered")
            dll = directory / "cef_binary_158.0.7+g8900448+chromium-158.0.8127.108_windows64_minimal/Release/libcef.dll"
            dll.parent.mkdir(parents=True)
            dll.write_bytes(b"do not load")
            # Let the selected shell load its own built-in modules. Python may
            # have inherited PowerShell 7's module path for Windows PowerShell 5.
            env = {k: v for k, v in os.environ.items() if k.upper() != "PSMODULEPATH"}
            result = subprocess.run([POWERSHELL, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File",
                                     str(ROOT / "scripts/fetch_cef_windows.ps1"),
                                     "-DestinationRoot", str(directory), "-Offline"],
                                    capture_output=True, text=True, timeout=30, env=env)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("SHA-256 mismatch", result.stderr)
            self.assertEqual(dll.read_bytes(), b"do not load")


if __name__ == "__main__":
    unittest.main()
