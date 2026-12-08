import fcntl
import shutil
import stat
import subprocess
import time
from pathlib import Path
from typing import List

from dumptool.clients.dbus_client import DBusClient, DBusError
from dumptool.models import DumpInfo, DumpType


DUMP_ROOT = Path("/var/lib/phosphor-debug-collector")
DUMP_STORE_NAMES = ("dumps", "opdump", "faultlogs")
DUMP_RESET_LOCK = Path("/run/dumptool-reset.lock")
DUMP_MANAGER_UNIT = f"{DBusClient.BUSNAME}.service"
DUMP_MONITOR_UNIT = "openpower-dump-monitor.service"
DUMP_UNITS = (DUMP_MANAGER_UNIT, DUMP_MONITOR_UNIT)
SYSTEMCTL_TIMEOUT = 120


class DumpResetError(RuntimeError):
    """A failure to clear local dumps or restore the services."""


class DumpWaitTimeout(RuntimeError):
    """A dump did not reach a terminal state within the requested timeout."""


class DumpService:
    def __init__(self):
        self.client = DBusClient()

    def list_dumps(self) -> List[DumpInfo]:
        dumps = self.client.list_dumps()
        return [self.client.get_dump_info(d.object_path) for d in dumps]

    def create_dump(
        self,
        dump_type: DumpType,
        error_log_id=None,
        failing_unit_id=None,
    ) -> str:
        return self.client.create_dump(
            dump_type,
            error_log_id,
            failing_unit_id,
        )

    def delete_dump(self, dump_id: str) -> bool:
        dumps = self.client.list_dumps()
        dump = next((d for d in dumps if d.id == dump_id), None)

        if not dump:
            raise ValueError(f"Dump ID {dump_id} not found")

        return self.client.delete_dump(dump.object_path)

    def reset_dumps(self) -> None:
        try:
            with DUMP_RESET_LOCK.open("a") as lock:
                try:
                    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                except BlockingIOError as error:
                    raise DumpResetError(
                        "Another dump reset is in progress"
                    ) from error
                self._reset_dumps()
        except OSError as error:
            raise DumpResetError(str(error)) from error

    def _reset_dumps(self) -> None:
        active_units = [
            unit for unit in DUMP_UNITS if self._service_active(unit)
        ]
        units_to_restore = []
        errors = []
        try:
            for unit in reversed(active_units):
                # A failed or interrupted stop can still deactivate a unit.
                units_to_restore.append(unit)
                self._systemctl("stop", unit)

            for unit in DUMP_UNITS:
                if self._service_active(unit):
                    raise DumpResetError(f"{unit} is still active")
            if self.client.dump_manager_has_owner():
                raise DumpResetError("The dump manager is still on D-Bus")

            for store in self._dump_stores():
                for entry in store.iterdir():
                    if stat.S_ISDIR(entry.lstat().st_mode):
                        shutil.rmtree(entry)
                    else:
                        entry.unlink()
        except (DBusError, DumpResetError, OSError) as error:
            errors.append(str(error))
        except KeyboardInterrupt:
            errors.append("Dump reset interrupted")
        finally:
            for unit in reversed(units_to_restore):
                try:
                    self._systemctl("start", unit)
                except DumpResetError as error:
                    errors.append(str(error))

        if errors:
            raise DumpResetError("\n".join(errors))

        for unit in active_units:
            if not self._service_active(unit):
                raise DumpResetError(f"Failed to restore {unit}")

        for store in self._dump_stores():
            if next(store.iterdir(), None) is not None:
                raise DumpResetError(f"Dump storage is not empty at {store}")

        if DUMP_MANAGER_UNIT in active_units:
            entries = self.client.list_dumps()
            if entries:
                raise DumpResetError(
                    f"Dump entries remain after reset, including "
                    f"{entries[0].object_path}"
                )
        elif self.client.dump_manager_has_owner():
            raise DumpResetError("The dump manager started during reset")

    @staticmethod
    def _dump_stores() -> List[Path]:
        paths = [DUMP_ROOT] + [DUMP_ROOT / name for name in DUMP_STORE_NAMES]
        stores = []
        for path in paths:
            try:
                mode = path.lstat().st_mode
            except FileNotFoundError:
                continue
            if not stat.S_ISDIR(mode):
                raise DumpResetError(f"Expected a dump directory at {path}")
            if path != DUMP_ROOT:
                stores.append(path)
        return stores

    def _service_active(self, unit: str) -> bool:
        output = self._systemctl(
            "show", unit, "--property=LoadState", "--property=ActiveState"
        )
        properties = dict(
            line.split("=", 1) for line in output.splitlines() if "=" in line
        )
        load_state = properties.get("LoadState")
        active_state = properties.get("ActiveState")
        if load_state == "loaded" and active_state == "active":
            return True
        if active_state in ("inactive", "failed") and load_state in (
            "loaded",
            "masked",
        ):
            return False
        if unit == DUMP_MONITOR_UNIT and (load_state, active_state) == (
            "not-found",
            "inactive",
        ):
            return False
        raise DumpResetError(
            f"Cannot reset with {unit} in state {load_state}/{active_state}"
        )

    @staticmethod
    def _systemctl(action: str, unit: str, *options: str) -> str:
        command = ["systemctl", "--no-ask-password", action, *options, unit]
        try:
            result = subprocess.run(
                command,
                capture_output=True,
                text=True,
                timeout=SYSTEMCTL_TIMEOUT,
            )
        except OSError as error:
            raise DumpResetError(
                f"Could not {action} {unit} using systemctl. {error}"
            ) from error
        except subprocess.TimeoutExpired as error:
            raise DumpResetError(
                f"Timed out trying to {action} {unit}"
            ) from error
        if result.returncode:
            detail = result.stderr.strip() or result.stdout.strip()
            detail = detail or f"systemctl exited with {result.returncode}"
            raise DumpResetError(f"Could not {action} {unit}. {detail}")
        return result.stdout.strip()

    def get_dump_info(self, dump_id: str) -> DumpInfo:
        dumps = self.client.list_dumps()

        dump = next((d for d in dumps if d.id == dump_id), None)

        if not dump:
            raise ValueError(f"Dump ID {dump_id} not found")

        return self.client.get_dump_info(dump.object_path)

    def wait_for_dump(
        self,
        dump_id: str,
        timeout: float,
        poll_interval: float = 1.0,
        object_path=None,
    ) -> DumpInfo:
        deadline = time.monotonic() + timeout

        if object_path is None:
            dumps = self.client.list_dumps()
            dump = next(
                (entry for entry in dumps if entry.id == dump_id), None
            )
            if not dump:
                raise ValueError(f"Dump ID {dump_id} not found")
            object_path = dump.object_path

        while True:
            info = self.client.get_dump_info(object_path)
            if info.is_terminal:
                return info

            remaining = deadline - time.monotonic()
            if remaining <= 0:
                unit = "second" if timeout == 1 else "seconds"
                raise DumpWaitTimeout(
                    f"Dump {dump_id} did not complete within"
                    f" {timeout:g} {unit}"
                )

            time.sleep(min(poll_interval, remaining))
