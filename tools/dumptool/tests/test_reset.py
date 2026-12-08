import contextlib
import fcntl
import io
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from dumptool import cli
from dumptool.services import dump_service
from dumptool.services.dump_service import DUMP_MANAGER_UNIT, DUMP_MONITOR_UNIT


class DumpResetTests(unittest.TestCase):
    def setUp(self):
        tempdir = tempfile.TemporaryDirectory()
        self.addCleanup(tempdir.cleanup)
        temp_path = Path(tempdir.name)
        self.root = temp_path / "phosphor-debug-collector"
        self.lock_path = temp_path / "dumptool-reset.lock"
        self.root.mkdir()
        for name in ("dumps", "opdump", "faultlogs"):
            (self.root / name).mkdir()

        self.active_units = {DUMP_MANAGER_UNIT, DUMP_MONITOR_UNIT}
        self.uninstalled_units = set()
        self.exited_units = set()
        self.failures = {}
        self.calls = []
        self.manager_still_on_bus = False
        self.dump_tree = "└─ /xyz/openbmc_project/dump/system\n"
        paths = patch.multiple(
            dump_service, DUMP_ROOT=self.root, DUMP_RESET_LOCK=self.lock_path
        )
        paths.start()
        self.addCleanup(paths.stop)
        runner = patch.object(dump_service.subprocess, "run", self.run_command)
        runner.start()
        self.addCleanup(runner.stop)

    def run_command(self, command, **kwargs):
        if command[0] == "systemctl":
            action = command[2]
            unit = command[-1]
            self.assertIn(unit, (DUMP_MANAGER_UNIT, DUMP_MONITOR_UNIT))
            if action == "show":
                load = (
                    "not-found" if unit in self.uninstalled_units else "loaded"
                )
                state = "active" if unit in self.active_units else "inactive"
                output = f"LoadState={load}\nActiveState={state}\n"
                return subprocess.CompletedProcess(command, 0, output, "")

            self.calls.append((action, unit))
            if action == "stop":
                self.active_units.discard(unit)
            if (action, unit) in self.failures:
                error = self.failures[action, unit]
                return subprocess.CompletedProcess(command, 1, "", error)
            if action == "start" and unit not in self.exited_units:
                self.active_units.add(unit)
            return subprocess.CompletedProcess(command, 0, "", "")

        if command[0] == "busctl" and "NameHasOwner" in command:
            self.calls.append(("owner", DUMP_MANAGER_UNIT))
            owns_name = (
                self.manager_still_on_bus
                or DUMP_MANAGER_UNIT in self.active_units
            )
            output = "b true\n" if owns_name else "b false\n"
            return subprocess.CompletedProcess(command, 0, output, "")
        if command[:2] == ["busctl", "tree"]:
            self.calls.append(("tree", DUMP_MANAGER_UNIT))
            self.assertIn(DUMP_MANAGER_UNIT, self.active_units)
            return subprocess.CompletedProcess(command, 0, self.dump_tree, "")
        self.fail(f"Unexpected command {command}")

    def reset(self):
        stdout = io.StringIO()
        stderr = io.StringIO()
        with contextlib.redirect_stdout(stdout):
            with contextlib.redirect_stderr(stderr):
                status = cli.main(["reset"])
        return status, stdout.getvalue(), stderr.getvalue()

    def test_reset_clears_contents_and_verifies_entries_after_restart(self):
        (self.root / "dumps/.old").write_text("orphan dump")
        package = self.root / "opdump/20000001"
        package.mkdir()
        (package / "SYSDUMP").write_text("package")
        (self.root / "faultlogs/1.json").write_text("fault log")
        (self.root / "tmp").mkdir()
        staged = self.root / "tmp/sysdump_1"
        staged.write_text("PLDM staging")
        (package / "staging-link").symlink_to(staged)

        status, stdout, stderr = self.reset()

        self.assertEqual(status, 0, stderr)
        self.assertIn("cleared", stdout)
        for name in ("dumps", "opdump", "faultlogs"):
            self.assertEqual(list((self.root / name).iterdir()), [])
        self.assertEqual(staged.read_text(), "PLDM staging")
        self.assertEqual(
            self.calls,
            [
                ("stop", DUMP_MONITOR_UNIT),
                ("stop", DUMP_MANAGER_UNIT),
                ("owner", DUMP_MANAGER_UNIT),
                ("start", DUMP_MANAGER_UNIT),
                ("start", DUMP_MONITOR_UNIT),
                ("tree", DUMP_MANAGER_UNIT),
            ],
        )

    def test_absent_monitor_and_missing_store_are_supported(self):
        self.uninstalled_units.add(DUMP_MONITOR_UNIT)
        self.active_units.remove(DUMP_MONITOR_UNIT)
        (self.root / "opdump").rmdir()

        status, _, stderr = self.reset()

        self.assertEqual(status, 0, stderr)
        self.assertEqual(self.active_units, {DUMP_MANAGER_UNIT})
        self.assertNotIn(("start", DUMP_MONITOR_UNIT), self.calls)

    def test_inactive_units_are_left_inactive(self):
        self.active_units.clear()
        dump = self.root / "dumps/dump.tar.xz"
        dump.write_text("dump")

        status, _, stderr = self.reset()

        self.assertEqual(status, 0, stderr)
        self.assertFalse(dump.exists())
        self.assertEqual(
            self.calls,
            [("owner", DUMP_MANAGER_UNIT), ("owner", DUMP_MANAGER_UNIT)],
        )

    def test_stop_failure_preserves_files_and_restores_units(self):
        dump = self.root / "dumps/dump.tar.xz"
        dump.write_text("dump")
        self.failures["stop", DUMP_MANAGER_UNIT] = "stop job failed"

        status, stdout, stderr = self.reset()

        self.assertEqual(status, 1)
        self.assertIn("stop job failed", stderr)
        self.assertEqual(stdout, "")
        self.assertEqual(dump.read_text(), "dump")
        self.assertEqual(
            self.active_units, {DUMP_MANAGER_UNIT, DUMP_MONITOR_UNIT}
        )

    def test_running_manager_prevents_deletion(self):
        dump = self.root / "dumps/dump.tar.xz"
        dump.write_text("dump")
        self.manager_still_on_bus = True

        status, _, stderr = self.reset()

        self.assertEqual(status, 1)
        self.assertIn("still on D-Bus", stderr)
        self.assertTrue(dump.exists())

    def test_cleanup_and_restart_failures_are_both_reported(self):
        (self.root / "dumps/1").mkdir()
        self.failures["start", DUMP_MANAGER_UNIT] = "start job failed"
        with patch.object(
            dump_service.shutil,
            "rmtree",
            side_effect=PermissionError("cannot remove"),
        ):
            status, stdout, stderr = self.reset()

        self.assertEqual(status, 1)
        self.assertEqual(stdout, "")
        self.assertIn("cannot remove", stderr)
        self.assertIn("start job failed", stderr)
        self.assertIn(("start", DUMP_MONITOR_UNIT), self.calls)

    def test_monitor_exiting_after_start_is_reported(self):
        self.exited_units.add(DUMP_MONITOR_UNIT)

        status, stdout, stderr = self.reset()

        self.assertEqual(status, 1)
        self.assertEqual(stdout, "")
        self.assertIn(f"Failed to restore {DUMP_MONITOR_UNIT}", stderr)

    def test_symlinked_store_is_rejected(self):
        dumps = self.root / "dumps"
        dumps.rmdir()
        target = self.root / "unrelated"
        target.mkdir()
        keep = target / "keep"
        keep.write_text("outside dump storage")
        dumps.symlink_to(target, target_is_directory=True)

        status, _, stderr = self.reset()

        self.assertEqual(status, 1)
        self.assertIn("Expected a dump directory", stderr)
        self.assertEqual(keep.read_text(), "outside dump storage")
        self.assertEqual(
            self.active_units, {DUMP_MANAGER_UNIT, DUMP_MONITOR_UNIT}
        )

    def test_remaining_dbus_entry_is_reported_as_failure(self):
        path = "/xyz/openbmc_project/dump/system/entry/20000000"
        self.dump_tree += f"└─ {path}\n"

        status, stdout, stderr = self.reset()

        self.assertEqual(status, 1)
        self.assertEqual(stdout, "")
        self.assertIn(path, stderr)

    def test_concurrent_reset_is_rejected_before_stopping_services(self):
        with self.lock_path.open("a") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            status, _, stderr = self.reset()

        self.assertEqual(status, 1)
        self.assertIn("Another dump reset is in progress", stderr)
        self.assertEqual(self.calls, [])
