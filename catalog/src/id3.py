"""Strict, dependency-free ID3v2.2/2.3/2.4 and ID3v1 parsing.

Every unsupported construct refuses by name: this parser never silently
de-unsynchronises, skips an extended header, ignores a footer or decodes a
compressed/encrypted/grouped frame. Refusal codes are the codes named in
``docs/RELEASE_SONG.md`` and ``docs/ID3_INGEST.md``.

``Id3Document.version`` is ``(0, 0)`` when no ID3v2 tag is present;
``v2_end`` is the byte offset at which audio starts after the parsed ID3v2 tag.
"""

from __future__ import annotations

import base64
import re
from dataclasses import dataclass

__all__ = [
    "Id3Frame", "Id3Document", "Id3Refusal", "decode_text", "text_terminator",
    "text_split", "parse_id3", "strip_id3",
]

_VERSIONS = frozenset({(2, 2), (2, 3), (2, 4)})
_FRAME_ID = re.compile(r"[A-Z0-9]+\Z")
_V1_GENRES = (
    "Blues", "Classic Rock", "Country", "Dance", "Disco", "Funk", "Grunge",
    "Hip-Hop", "Jazz", "Metal", "New Age", "Oldies", "Other", "Pop", "R&B",
    "Rap", "Reggae", "Rock", "Techno", "Industrial", "Alternative", "Ska",
    "Death Metal", "Pranks", "Soundtrack", "Euro-Techno", "Ambient", "Trip-Hop",
    "Vocal", "Jazz+Funk", "Fusion", "Trance", "Classical", "Instrumental",
    "Acid", "Jazz", "House", "Game", "Sound Clip", "Gospel", "Noise",
    "AlternRock", "Bass", "Soul", "Punk", "Space", "Meditative",
    "Instrumental Pop", "Instrumental Rock", "Ethnic", "Gothic", "Darkwave",
    "Techno-Industrial", "Electronic", "Pop-Folk", "Eurodance", "Dream",
    "Southern Rock", "Comedy", "Cult", "Gangsta", "Top 40", "Christian Rap",
    "Pop/Funk", "Jungle", "Native American", "Cabaret", "New Wave",
    "Psychadelic", "Rave", "Showtunes", "Trailer", "Lo-Fi", "Tribal",
    "Acid Punk", "Pole", "Northern Soul", "Pornographic",
)


class Id3Refusal(ValueError):
    """A named refusal. ``code`` is one of the codes in docs/ID3_INGEST.md."""

    def __init__(self, code: str, detail: str):
        self.code = code
        self.detail = detail
        super().__init__(f"{code}: {detail}")


@dataclass
class Id3Frame:
    """A parsed frame. ``value`` is the payload after structural bytes."""

    id: str
    encoding: int
    language: str
    description: str
    flags: int
    value: bytes
    base64: str | None = None

    def __post_init__(self) -> None:
        if self.base64 is None:
            self.base64 = base64.b64encode(self.value).decode("ascii")


@dataclass
class Id3Document:
    version: tuple[int, int]
    frames: list[Id3Frame]
    v1: bool
    v2_end: int = 0


def decode_text(raw: bytes, encoding: int, what: str = "text") -> str:
    """Decode an ID3 text payload. Encoding 1 requires an explicit BOM."""
    if encoding not in (0, 1, 2, 3):
        raise Id3Refusal("BAD_TEXT_ENCODING", f"{what}: unknown text encoding {encoding}")
    if encoding == 0:
        return bytes(raw).decode("latin-1")
    if encoding == 3:
        try:
            return bytes(raw).decode("utf-8")
        except UnicodeDecodeError as exc:
            raise Id3Refusal("BAD_TEXT_ENCODING", f"{what}: invalid UTF-8 ({exc})") from None
    if encoding == 2:
        try:
            return bytes(raw).decode("utf-16-be")
        except UnicodeDecodeError as exc:
            raise Id3Refusal("BAD_TEXT_ENCODING", f"{what}: invalid UTF-16BE ({exc})") from None
    if raw == b"":
        return ""
    if len(raw) < 2 or raw[:2] not in (b"\xff\xfe", b"\xfe\xff"):
        raise Id3Refusal("BAD_TEXT_ENCODING", f"{what}: UTF-16 without a byte order mark")
    try:
        return bytes(raw).decode("utf-16")
    except UnicodeDecodeError as exc:
        raise Id3Refusal("BAD_TEXT_ENCODING", f"{what}: invalid UTF-16 ({exc})") from None


def text_terminator(encoding: int) -> bytes:
    """The NUL terminator width for a text encoding."""
    if encoding not in (0, 1, 2, 3):
        raise Id3Refusal("BAD_TEXT_ENCODING", f"unknown text encoding {encoding}")
    return b"\x00\x00" if encoding in (1, 2) else b"\x00"


def text_split(raw: bytes, encoding: int) -> list[bytes]:
    """Split NUL-separated ID3 text values on encoding-aligned boundaries."""
    term = text_terminator(encoding)
    if len(term) == 1:
        return raw.split(term)
    parts: list[bytes] = []
    start = 0
    index = 0
    while index + 1 < len(raw):
        if raw[index] == 0 and raw[index + 1] == 0:
            parts.append(raw[start:index])
            index += 2
            start = index
        else:
            index += 2
    parts.append(raw[start:])
    return parts


def _split_term(payload: bytes, pos: int, encoding: int, what: str) -> tuple[str, bytes]:
    term = text_terminator(encoding)
    if len(term) == 1:
        end = payload.find(term, pos)
    else:
        end = -1
        index = pos
        while index + 1 < len(payload):
            if payload[index] == 0 and payload[index + 1] == 0:
                end = index
                break
            index += 2
    if end < 0:
        raise Id3Refusal("TRUNCATED_FRAME", f"{what}: missing NUL terminator")
    raw = payload[pos:end]
    return decode_text(raw, encoding, what), payload[end + len(term):]


def _syncsafe(raw: bytes, code: str) -> int:
    if len(raw) != 4 or any(byte & 0x80 for byte in raw):
        raise Id3Refusal(code, "syncsafe size byte has its high bit set")
    return (raw[0] << 21) | (raw[1] << 14) | (raw[2] << 7) | raw[3]


def _frame(frame_id: str, encoding: int, language: str, description: str,
           flags: int, value: bytes) -> Id3Frame:
    return Id3Frame(frame_id, encoding, language, description, flags, bytes(value))


def _parse_payload(frame_id: str, payload: bytes, version: tuple[int, int],
                   flags: int) -> Id3Frame:
    """Decode a frame body. Unknown binary frames are kept verbatim."""
    if frame_id in ("TXXX", "TXX"):
        if not payload:
            raise Id3Refusal("BAD_TEXT_ENCODING", f"{frame_id}: missing text encoding byte")
        encoding = payload[0]
        description, rest = _split_term(payload, 1, encoding, f"{frame_id} description")
        decode_text(rest, encoding, f"{frame_id} value")
        return _frame(frame_id, encoding, "", description, flags, rest)

    if frame_id in ("COMM", "COM"):
        if len(payload) < 4:
            raise Id3Refusal("TRUNCATED_FRAME", f"{frame_id}: missing language")
        encoding = payload[0]
        language = payload[1:4].decode("latin-1")
        if not re.fullmatch(r"[a-z]{3}", language):
            raise Id3Refusal("BAD_TEXT_ENCODING", f"{frame_id}: language {language!r} is not ISO-639-2")
        description, rest = _split_term(payload, 4, encoding, f"{frame_id} description")
        decode_text(rest, encoding, f"{frame_id} value")
        return _frame(frame_id, encoding, language, description, flags, rest)

    if frame_id in ("APIC", "PIC"):
        if not payload:
            raise Id3Refusal("BAD_TEXT_ENCODING", f"{frame_id}: missing text encoding byte")
        encoding = payload[0]
        if version == (2, 2):
            if len(payload) < 4:
                raise Id3Refusal("TRUNCATED_FRAME", f"{frame_id}: missing image format")
            payload[1:4].decode("latin-1")
            pos = 4
            if pos >= len(payload):
                raise Id3Refusal("TRUNCATED_FRAME", f"{frame_id}: missing picture type")
            pos += 1
        else:
            mime_end = payload.find(b"\x00", 1)
            if mime_end < 0:
                raise Id3Refusal("TRUNCATED_FRAME", f"{frame_id}: missing MIME terminator")
            payload[1:mime_end].decode("latin-1")
            pos = mime_end + 1
            if pos >= len(payload):
                raise Id3Refusal("TRUNCATED_FRAME", f"{frame_id}: missing picture type")
            pos += 1
        description, image = _split_term(payload, pos, encoding, f"{frame_id} description")
        return _frame(frame_id, encoding, "", description, flags, image)

    if frame_id in ("POPM", "POP"):
        email, rest = _split_term(payload, 0, 0, f"{frame_id} email")
        if not rest:
            raise Id3Refusal("TRUNCATED_FRAME", f"{frame_id}: missing rating byte")
        return _frame(frame_id, 0, "", email, flags, rest)

    if frame_id.startswith("T"):
        if not payload:
            raise Id3Refusal("BAD_TEXT_ENCODING", f"{frame_id}: missing text encoding byte")
        encoding = payload[0]
        decode_text(payload[1:], encoding, frame_id)
        return _frame(frame_id, encoding, "", "", flags, payload[1:])

    return _frame(frame_id, 0, "", "", flags, payload)


def _tag_flags(flags: int) -> None:
    names = ((0x80, "unsynchronisation"), (0x40, "extended header"),
             (0x20, "experimental"), (0x10, "footer"))
    unsupported = [name for bit, name in names if flags & bit]
    if unsupported:
        raise Id3Refusal("UNSUPPORTED_FLAGS", "tag flags: " + ", ".join(unsupported))
    if flags & 0x0F:
        raise Id3Refusal("BAD_HEADER", f"reserved tag flag bits set: 0x{flags & 0x0F:02x}")


def _frame_flags(raw: bytes, version: tuple[int, int]) -> int:
    if version == (2, 3):
        status, fmt = raw[0], raw[1]
        unsupported = [name for bit, name in (
            (0x80, "compression"), (0x40, "encryption"), (0x20, "grouping")
        ) if fmt & bit]
        reserved = (status & 0x1F) | (fmt & 0x1F)
        allowed = status & 0xE0
    else:
        status, fmt = raw[0], raw[1]
        unsupported = [name for bit, name in (
            (0x08, "grouping"), (0x04, "compression"), (0x02, "encryption"),
            (0x01, "unsynchronisation")
        ) if fmt & bit]
        reserved = (status & 0x1F) | (fmt & 0xF0)
        allowed = status & 0xE0
    if unsupported:
        raise Id3Refusal("UNSUPPORTED_FLAGS", "frame flags: " + ", ".join(unsupported))
    if reserved:
        raise Id3Refusal("UNSUPPORTED_FLAGS", f"frame flags: reserved bits 0x{reserved:02x}")
    return allowed


def _parse_v2(data: bytes) -> tuple[Id3Document, int]:
    if len(data) < 10:
        raise Id3Refusal("BAD_HEADER", "ID3v2 header is shorter than 10 bytes")
    if data[:3] != b"ID3":
        raise Id3Refusal("BAD_HEADER", "ID3v2 magic is missing")
    version = (data[3], data[4])
    if version not in _VERSIONS:
        raise Id3Refusal("UNSUPPORTED_VERSION", f"ID3v2.{version[0]}.{version[1]}")
    _tag_flags(data[5])
    size = _syncsafe(data[6:10], "BAD_HEADER")
    end = 10 + size
    if end > len(data):
        raise Id3Refusal("TRUNCATED_FRAME", f"tag declares {size} bytes, only {len(data) - 10} present")

    id_len = 3 if version == (2, 2) else 4
    header_len = id_len + (3 if version == (2, 2) else 6)
    pos, frames = 10, []
    while pos < end:
        if data[pos] == 0:
            if any(data[pos:end]):
                raise Id3Refusal("BAD_FRAME_ID", "non-zero padding after frame list")
            break
        if pos + header_len > end:
            raise Id3Refusal("TRUNCATED_FRAME", "partial frame header")
        raw_id = data[pos:pos + id_len]
        frame_id = raw_id.decode("latin-1")
        if not _FRAME_ID.fullmatch(frame_id):
            raise Id3Refusal("BAD_FRAME_ID", f"invalid frame id {frame_id!r}")
        if version == (2, 2):
            frame_size = int.from_bytes(data[pos + 3:pos + 6], "big")
            flags = 0
        else:
            if version == (2, 4):
                frame_size = _syncsafe(data[pos + 4:pos + 8], "BAD_FRAME_SIZE")
            else:
                frame_size = int.from_bytes(data[pos + 4:pos + 8], "big")
            flags = _frame_flags(data[pos + 8:pos + 10], version)
        if frame_size == 0:
            raise Id3Refusal("BAD_FRAME_SIZE", f"{frame_id}: zero-length frame")
        body_start = pos + header_len
        if body_start + frame_size > end:
            raise Id3Refusal("BAD_FRAME_SIZE", f"{frame_id}: frame exceeds tag size")
        frames.append(_parse_payload(frame_id, data[body_start:body_start + frame_size],
                                     version, flags))
        pos = body_start + frame_size
    return Id3Document(version, frames, False, end), end


def _v1_text(raw: bytes) -> str:
    return bytes(raw).split(b"\x00", 1)[0].rstrip(b" ").decode("latin-1")


def _parse_v1(data: bytes) -> tuple[bool, list[Id3Frame]]:
    if len(data) < 128 or data[-128:-125] != b"TAG":
        return False, []
    block = data[-128:]
    if block[125] == 0 and block[126] != 0:
        comment = _v1_text(block[97:125])
        track = block[126]
    else:
        comment = _v1_text(block[97:127])
        track = 0
    genre_index = block[127]
    genre = _V1_GENRES[genre_index] if genre_index < len(_V1_GENRES) else f"Unknown({genre_index})"
    values = (
        ("VTI2", _v1_text(block[3:33])),
        ("VTP1", _v1_text(block[33:63])),
        ("VALB", _v1_text(block[63:93])),
        ("VYER", _v1_text(block[93:97])),
        ("VCOM", comment),
        ("VTRK", str(track) if track else ""),
        ("VGEN", genre),
    )
    frames = [_frame(frame_id, 0, "", "", 0, value.encode("latin-1"))
              for frame_id, value in values if value]
    return True, frames


def parse_id3(data: bytes) -> Id3Document:
    """Parse bytes into an Id3Document; refuse every unsupported construct."""
    if not isinstance(data, (bytes, bytearray, memoryview)):
        raise Id3Refusal("BAD_HEADER", "audio data must be bytes")
    data = bytes(data)
    if data.startswith(b"ID3"):
        document, end = _parse_v2(data)
    else:
        document, end = Id3Document((0, 0), [], False), 0
    v1, v1_frames = _parse_v1(data)
    return Id3Document(document.version, document.frames + v1_frames, v1, end)


def strip_id3(data: bytes) -> bytes:
    """Return audio bytes with one leading ID3v2 tag and one trailing ID3v1 tag removed."""
    document = parse_id3(data)
    end = len(data) - 128 if document.v1 else len(data)
    return bytes(data[document.v2_end:end])
