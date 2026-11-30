from contextlib import closing
import csv
from dataclasses import dataclass
from datetime import datetime, timedelta, timezone
import hashlib
import os
from pathlib import Path
import struct
from tempfile import TemporaryDirectory
from typing import NamedTuple
from uuid import UUID


HEADER = struct.Struct("<8s32s32sQQQI36s64s")
ROW = struct.Struct("<6Q")
FIELDS = ["timestamp", "open", "high", "low", "close", "tick_volume"]
EPOCH = datetime(1970, 1, 1, tzinfo=timezone.utc)
MINUTE = 60
HOUR = 3600
SCALE = 10 ** 10
MAX_UINT64 = (1 << 64) - 1


@dataclass(frozen=True)
class Archive:
    rows: int
    first: int
    last: int
    sha256: str
    payload_sha256: str
    source_sha256: str

    @property
    def bytes(self) -> int:
        return HEADER.size + self.rows * ROW.size


class Bar(NamedTuple):
    timestamp: int
    opening: int
    high: int
    low: int
    close: int
    volume: int


def price(text: str, digits: int) -> int:
    whole, _, fraction = text.removeprefix("+").partition(".")
    fraction = fraction.rstrip("0")
    if (not whole.isascii() or not whole.isdigit() or len(fraction) > digits or
            (fraction and (not fraction.isascii() or not fraction.isdigit()))):
        raise ValueError("price does not match declared precision")
    value = int(whole) * SCALE + int(fraction.ljust(10, "0"))
    if not 0 < value <= MAX_UINT64:
        raise ValueError("price is outside archive range")
    return value


def parse_row(fields: list[str], period: int, digits: int) -> Bar:
    stamp = datetime.fromisoformat(fields[0])
    if stamp.utcoffset() != timedelta(0) or stamp.microsecond:
        raise ValueError("timestamp must identify a whole UTC second")
    delta = stamp - EPOCH
    timestamp = delta.days * 86400 + delta.seconds
    if timestamp < 0 or timestamp % period:
        raise ValueError("timestamp must align with its UTC bar interval")
    opening, high, low, close = (price(text, digits) for text in fields[1:5])
    if not low <= min(opening, close) <= max(opening, close) <= high:
        raise ValueError("inconsistent OHLC values")
    volume_text = fields[5]
    if not volume_text.isascii() or not volume_text.isdigit():
        raise ValueError("tick volume must be a nonnegative integer")
    volume = int(volume_text)
    if volume > MAX_UINT64:
        raise ValueError("tick volume is outside archive range")
    return Bar(timestamp, opening, high, low, close, volume)


def csv_lines(input_file, digest):
    for index, line in enumerate(input_file):
        if digest is not None:
            digest.update(line)
        yield line.decode("utf-8-sig" if index == 0 else "utf-8")


def read_bars(path: Path, period: int, digits: int, digest=None):
    with path.open("rb") as input_file:
        reader = csv.reader(csv_lines(input_file, digest), strict=True)
        previous = -1
        try:
            if next(reader, None) != FIELDS:
                raise ValueError(f"expected header {','.join(FIELDS)}")
            for fields in reader:
                if len(fields) != len(FIELDS):
                    raise ValueError("incorrect field count")
                bar = parse_row(fields, period, digits)
                if bar.timestamp <= previous:
                    raise ValueError("timestamps must be strictly increasing")
                previous = bar.timestamp
                yield bar
        except (ValueError, csv.Error) as error:
            raise ValueError(f"{path}:{max(1, reader.line_num)}: {error}") from error


class ArchiveWriter:
    def __init__(self, stream):
        self.stream = stream
        self.payload = hashlib.sha256()
        self.rows = 0
        self.first = self.last = 0
        stream.write(bytes(HEADER.size))

    def append(self, bar: Bar) -> None:
        encoded = ROW.pack(*bar)
        self.stream.write(encoded)
        self.payload.update(encoded)
        if self.rows == 0:
            self.first = bar.timestamp
        self.last = bar.timestamp
        self.rows += 1

    def finalize(self, magic: bytes, source: bytes, dataset: bytes, digits: int) -> Archive:
        if self.rows < 3:
            raise ValueError("each market archive requires at least three bars")
        header = HEADER.pack(magic, source, self.payload.digest(), self.rows,
                             self.first, self.last, digits, dataset, b"UTC")
        self.stream.seek(0)
        self.stream.write(header)
        self.stream.flush()
        os.fsync(self.stream.fileno())
        self.stream.seek(0)
        return Archive(self.rows, self.first, self.last, hashlib.file_digest(self.stream, "sha256").hexdigest(),
                       self.payload.hexdigest(), source.hex())


def match_hour(supplied: Bar | None, derived: Bar) -> Bar:
    if supplied is None or supplied[:5] != derived[:5]:
        stamp = datetime.fromtimestamp(derived.timestamp, timezone.utc).isoformat()
        raise ValueError(f"H1 OHLC does not match the M1 bars for hour {stamp}")
    return supplied


def pack_market_archives(source: Path, minutes_output: Path, signal_output: Path, *, signal_source: Path,
                         dataset_id: str, digits: int) -> tuple[Archive, Archive]:
    if not 0 <= digits <= 6:
        raise ValueError("price digits must be between zero and six")
    dataset = str(UUID(dataset_id)).encode("ascii")
    if dataset_id.encode("ascii") != dataset:
        raise ValueError("dataset ID must use canonical UUID notation")
    source_hash = hashlib.sha256()
    with (TemporaryDirectory(dir=minutes_output.parent) as minute_stage,
          TemporaryDirectory(dir=signal_output.parent) as signal_stage):
        minute_path, signal_path = Path(minute_stage) / "archive", Path(signal_stage) / "archive"
        with (minute_path.open("w+b") as minute_file, signal_path.open("w+b") as signal_file):
            minutes, signals = ArchiveWriter(minute_file), ArchiveWriter(signal_file)
            with (closing(read_bars(signal_source, HOUR, digits)) as signal_bars,
                  closing(read_bars(source, MINUTE, digits, source_hash)) as minute_bars):
                aggregate = None
                for minute in minute_bars:
                    minutes.append(minute)
                    hour = minute.timestamp // HOUR * HOUR
                    if aggregate is None or hour != aggregate.timestamp:
                        if aggregate is not None:
                            signals.append(match_hour(next(signal_bars, None), aggregate))
                        aggregate = minute._replace(timestamp=hour, volume=0)
                    else:
                        aggregate = Bar(hour, aggregate.opening, max(aggregate.high, minute.high),
                                        min(aggregate.low, minute.low), minute.close, 0)
                tail = next(signal_bars, None)
                if aggregate is not None:
                    if minutes.last % HOUR == HOUR - MINUTE:
                        signals.append(match_hour(tail, aggregate))
                    elif tail is not None:
                        match_hour(tail, aggregate)
                elif tail is not None:
                    raise ValueError("H1 CSV has no corresponding M1 bars")
                if next(signal_bars, None) is not None:
                    raise ValueError("H1 CSV contains hours beyond the completed M1 coverage")
            metadata = (minutes.finalize(b"AQSM1V01", source_hash.digest(), dataset, digits),
                        signals.finalize(b"AQSH1V01", source_hash.digest(), dataset, digits))
        os.link(minute_path, minutes_output)
        try:
            os.link(signal_path, signal_output)
        except OSError:
            minutes_output.unlink()
            raise
    return metadata
