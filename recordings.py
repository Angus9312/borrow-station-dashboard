"""Keep camera clips only for sessions without a successful RFID loan."""

from dataclasses import dataclass, field
from datetime import datetime
from pathlib import Path
import shutil
from tempfile import mkdtemp


@dataclass
class Recording:
    key: tuple
    borrowed: bool
    folder: Path | None = None
    part: Path | None = None
    parts: list[Path] = field(default_factory=list)
    keep: bool | None = None


class Recordings:
    """Called under the camera feed's condition lock."""

    def __init__(self, directory):
        self.directory = directory
        self.current = None
        self.last_state = "idle"
        self.last_file = None

    def observe(self, address, status, source):
        if self.directory is None:
            return
        key = (address, status.get("bootId"), status.get("session"))
        events = [event for event in status["events"] if isinstance(event, dict)]
        loans = [event["session"] for event in events
                 if event.get("action") == "borrow" and "session" in event]
        borrowed = status.get("borrowed") is True or key[2] in loans

        recording = self.current
        if recording is not None:
            same_boot = recording.key[:2] == key[:2]
            if same_boot:
                if recording.key == key:
                    recording.borrowed |= borrowed
                else:
                    recording.borrowed |= recording.key[2] in loans
            active = status.get("camera") in ("starting", "on", "no_inference")
            if recording.key == key and active:
                return
            ended = same_boot and (
                (recording.key == key and status.get("camera") == "off")
                or any(event.get("action") == "camera_stop" and event.get("session") == recording.key[2]
                       for event in events)
            )
            self.end(ended)

        if source is not None:
            self.current = Recording(key, borrowed)

    def start_part(self):
        recording = self.current
        if recording is None or recording.borrowed:
            return None, None
        try:
            if recording.folder is None:
                self.directory.mkdir(parents=True, exist_ok=True)
                recording.folder = Path(mkdtemp(prefix=".pending-", dir=self.directory))
            recording.part = recording.folder / f"{len(recording.parts) + 1:03}.mkv"
            return recording, recording.part
        except OSError:
            self.last_state = "error"
            return None, None

    def complete_part(self, recording, received_frames):
        part = recording.part
        recording.part = None
        try:
            if received_frames and part.is_file() and part.stat().st_size > 0:
                recording.parts.append(part)
            else:
                part.unlink(missing_ok=True)
                self.last_state = "error"
        except OSError:
            self.last_state = "error"
        self.finalize(recording)

    def end(self, confirmed=False):
        recording = self.current
        if recording is None:
            return
        self.current = None
        recording.keep = confirmed and not recording.borrowed
        self.finalize(recording)

    def finalize(self, recording):
        if recording.keep is None or recording.part is not None:
            return
        self.last_file = None
        if recording.borrowed:
            self.last_state = "discarded"
        elif not recording.keep:
            self.last_state = "interrupted"
        else:
            self.last_state = "error"
        try:
            if recording.keep and recording.parts:
                stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
                prefix = f"{stamp}-{recording.folder.name.removeprefix('.pending-')}"
                for index, part in enumerate(recording.parts, 1):
                    path = self.directory / f"{prefix}-{index:03}.mkv"
                    part.rename(path)
                    self.last_file = path.name
                self.last_state = "saved"
        except OSError:
            self.last_state = "error"
        finally:
            if recording.folder is not None:
                shutil.rmtree(recording.folder, ignore_errors=True)

    def snapshot(self, video_ready):
        if self.current is not None:
            if self.current.borrowed:
                return "discarding", None
            if self.current.part is not None and video_ready:
                return "recording", None
            if self.last_state == "error":
                return "error", None
            return "waiting", None
        return self.last_state, self.last_file
