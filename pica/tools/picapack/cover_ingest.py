"""cover_ingest.py — the named cover-image ingest contract for user files.

Contract id: ``pica-cover-ingest/1``. This is the single authoring-side
validator: picapack.py calls :func:`validate_cover_image` through
:func:`decode_cover_image` BEFORE Pillow decodes any pixel. Pica's v2 wire
(``pica/docs/CATALOG.md``) is unchanged: this module decides which bytes may
enter ``cover_source``; it does not add a frame, a size or a format to v2.

Authority: ``pica/docs/COVER-INGEST.md``. Supported magic bytes are JPEG
(SOI + marker), PNG (8-byte signature) and WebP (RIFF....WEBP). Extension or
MIME type is a cross-check, never the authority: a polyglot that claims
``.jpg`` but begins with PNG magic is refused by name.

Policy (all deliberate, all named):
* max edge 4096 px, max decoded pixel budget 4,000,000 px;
* no alpha (PNG tRNS/RGBA/grey-alpha, WebP VP8X alpha bit);
* no animation (PNG acTL, WebP VP8X animation bit);
* no non-identity EXIF orientation — do not silently rotate;
* no truncation or header that cannot declare its own dimensions.

Pillow 13.0.0 is the pinned authoring ORACLE for the decode stage only; the
checks below are byte-level parsers and refuse before that decode is called.
"""
import io
import struct

from PIL import Image

CONTRACT_ID = "pica-cover-ingest/1"
SUPPORTED_FORMATS = ("JPEG", "PNG", "WEBP")
MAX_EDGE_PX = 4096
MAX_PIXEL_BUDGET = 4_000_000
MIN_SOURCE_EDGE_PX = 352  # 2 x the 176-px MEDALLION: no authoring upscale

# Stable refusal names. Never invent an ad-hoc string at a call site: a
# caller can branch on these, and the tests pin each one against a fixture.
REFUSALS = (
    "COVER_EMPTY",
    "COVER_MAGIC_UNSUPPORTED",
    "COVER_FORMAT_MISMATCH",
    "COVER_TRUNCATED",
    "COVER_DIMENSION_UNREADABLE",
    "COVER_DIMENSION_LIMIT",
    "COVER_PIXEL_BUDGET",
    "COVER_SOURCE_TOO_SMALL",
    "COVER_ALPHA_FORBIDDEN",
    "COVER_ANIMATED_FORBIDDEN",
    "COVER_EXIF_ORIENTATION_FORBIDDEN",
    "COVER_EXIF_UNREADABLE",
    "COVER_DECODE_FAILED",
)

_EXT_FORMAT = {
    ".jpg": "JPEG", ".jpeg": "JPEG",
    ".png": "PNG", ".webp": "WEBP",
}


class CoverIngestRefusal(Exception):
    """A named refusal. ``name`` is one of :data:`REFUSALS`."""

    def __init__(self, name, detail=""):
        if name not in REFUSALS:
            raise ValueError("unregistered cover refusal %r" % (name,))
        self.name = name
        self.detail = detail
        super().__init__(("%s: %s" % (name, detail)) if detail else name)


class CoverInfo:
    """Header facts, read without decoding the image."""

    __slots__ = ("format", "width", "height", "orientation")

    def __init__(self, format, width, height, orientation=1):
        self.format = format
        self.width = width
        self.height = height
        self.orientation = orientation

    def __repr__(self):
        return ("CoverInfo(format=%r, width=%d, height=%d, orientation=%d)"
                % (self.format, self.width, self.height, self.orientation))


def _refuse(name, detail=""):
    raise CoverIngestRefusal(name, detail)


def _u16be(b, at):
    return struct.unpack_from(">H", b, at)[0]


def _u32be(b, at):
    return struct.unpack_from(">I", b, at)[0]


def _u32le(b, at):
    return struct.unpack_from("<I", b, at)[0]


def sniff_format(data, filename=None):
    """Return the format named by the MAGIC BYTES, not by the filename.

    A filename, when supplied, is only a cross-check: disagreement is a
    ``COVER_FORMAT_MISMATCH`` refusal rather than a reason to trust either
    claim. A file with no recognised magic is ``COVER_MAGIC_UNSUPPORTED``.
    """
    if not isinstance(data, (bytes, bytearray)) or not data:
        _refuse("COVER_EMPTY", "no bytes")
    data = bytes(data)
    if data.startswith(b"\xff\xd8\xff"):
        fmt = "JPEG"
    elif data.startswith(b"\x89PNG\r\n\x1a\n"):
        fmt = "PNG"
    elif len(data) >= 12 and data[:4] == b"RIFF" and data[8:12] == b"WEBP":
        fmt = "WEBP"
    else:
        _refuse("COVER_MAGIC_UNSUPPORTED", data[:8].hex())
    if filename:
        import os
        expected = _EXT_FORMAT.get(os.path.splitext(str(filename))[1].lower())
        if expected is not None and expected != fmt:
            _refuse("COVER_FORMAT_MISMATCH",
                    "%s claims %s, magic says %s"
                    % (filename, expected, fmt))
    return fmt


def _geometry(width, height):
    if width <= 0 or height <= 0:
        _refuse("COVER_DIMENSION_UNREADABLE",
                "declared %dx%d" % (width, height))
    if width > MAX_EDGE_PX or height > MAX_EDGE_PX:
        _refuse("COVER_DIMENSION_LIMIT",
                "%dx%d exceeds %d px edge" % (width, height, MAX_EDGE_PX))
    if width * height > MAX_PIXEL_BUDGET:
        _refuse("COVER_PIXEL_BUDGET",
                "%dx%d = %d px > %d"
                % (width, height, width * height, MAX_PIXEL_BUDGET))
    if min(width, height) < MIN_SOURCE_EDGE_PX:
        _refuse("COVER_SOURCE_TOO_SMALL",
                "crop edge %d < %d" % (min(width, height),
                                       MIN_SOURCE_EDGE_PX))


def _exif_orientation(payload):
    """Read EXIF IFD0 tag 0x0112 from an APP1 payload. Absent means 1."""
    if not payload.startswith(b"Exif\x00\x00"):
        return 1
    tiff = payload[6:]
    if len(tiff) < 8:
        _refuse("COVER_EXIF_UNREADABLE", "short TIFF header")
    endian = "<" if tiff[:2] == b"II" else ">" if tiff[:2] == b"MM" else None
    if endian is None or struct.unpack_from(endian + "H", tiff, 2)[0] != 42:
        _refuse("COVER_EXIF_UNREADABLE", "bad TIFF endian/magic")
    ifd = struct.unpack_from(endian + "I", tiff, 4)[0]
    if ifd + 2 > len(tiff):
        _refuse("COVER_EXIF_UNREADABLE", "IFD outside APP1")
    count = struct.unpack_from(endian + "H", tiff, ifd)[0]
    for i in range(count):
        at = ifd + 2 + 12 * i
        if at + 12 > len(tiff):
            _refuse("COVER_EXIF_UNREADABLE", "IFD entry outside APP1")
        tag, typ, n = struct.unpack_from(endian + "HHI", tiff, at)
        if tag == 0x0112:
            if typ != 3 or n != 1:
                _refuse("COVER_EXIF_UNREADABLE", "orientation not one SHORT")
            return struct.unpack_from(endian + "H", tiff, at + 8)[0]
    return 1


def _jpeg_info(data):
    """Walk JPEG segments: SOF geometry and APP1 EXIF, no pixel decode."""
    at, width, height, orientation = 2, 0, 0, 1
    while at < len(data):
        while at < len(data) and data[at] == 0xFF:
            at += 1
        if at >= len(data):
            break
        marker = data[at]
        at += 1
        if marker in (0x01, 0xD8) or 0xD0 <= marker <= 0xD7:
            continue
        if marker == 0xD9:  # EOI
            break
        if at + 2 > len(data):
            _refuse("COVER_TRUNCATED", "segment length at %d" % at)
        seglen = _u16be(data, at)
        if seglen < 2 or at + seglen > len(data):
            _refuse("COVER_TRUNCATED", "segment %02x claims %d B" %
                    (marker, seglen))
        payload = data[at + 2:at + seglen]
        if marker == 0xE1:
            orientation = _exif_orientation(payload)
        if (0xC0 <= marker <= 0xCF
                and marker not in (0xC4, 0xC8, 0xCC)
                and len(payload) >= 5):
            h, w = _u16be(payload, 1), _u16be(payload, 3)
            if w and h:
                width, height = w, h
        at += seglen
        if marker == 0xDA:  # SOS: entropy bytes are not a segment stream
            if data.rfind(b"\xff\xd9") < 0:
                _refuse("COVER_TRUNCATED", "no EOI after SOS")
            break
    if not width or not height:
        _refuse("COVER_DIMENSION_UNREADABLE", "no SOF marker")
    _geometry(width, height)
    if orientation != 1:
        _refuse("COVER_EXIF_ORIENTATION_FORBIDDEN",
                "EXIF orientation %d (identity only)" % orientation)
    return CoverInfo("JPEG", width, height, orientation)


def _png_info(data):
    """Parse PNG chunk headers: IHDR geometry, tRNS alpha, acTL animation."""
    pos, width, height, alpha, animated, ended = 8, 0, 0, False, False, False
    while pos + 8 <= len(data):
        length = _u32be(data, pos)
        kind = data[pos + 4:pos + 8]
        body = pos + 8
        if body + length > len(data):
            _refuse("COVER_TRUNCATED", "%r claims %d B" % (kind, length))
        if kind == b"IHDR" and length >= 13:
            width, height = _u32be(data, body), _u32be(data, body + 4)
            colortype = data[body + 9]
            alpha = colortype in (4, 6)
        elif kind == b"tRNS":
            alpha = True
        elif kind == b"acTL":
            animated = True
        elif kind == b"IEND":
            ended = True
        pos = body + length + 4  # skip the CRC
    if not width or not height:
        _refuse("COVER_DIMENSION_UNREADABLE", "no IHDR")
    _geometry(width, height)
    if alpha:
        _refuse("COVER_ALPHA_FORBIDDEN", "PNG alpha/tRNS channel")
    if animated:
        _refuse("COVER_ANIMATED_FORBIDDEN", "PNG acTL (APNG)")
    if not ended:
        _refuse("COVER_TRUNCATED", "no IEND")
    return CoverInfo("PNG", width, height)


def _webp_info(data):
    """Parse the RIFF chunk chain: VP8/VP8L/VP8X geometry and policy bits."""
    pos = 12
    found = False
    while pos + 8 <= len(data):
        kind = data[pos:pos + 4]
        length = _u32le(data, pos + 4)
        body = pos + 8
        if body + length > len(data):
            _refuse("COVER_TRUNCATED", "%r claims %d B" % (kind, length))
        payload = data[body:body + length]
        if kind == b"VP8X" and len(payload) >= 10:
            flags = payload[0]
            if flags & 0x02:
                _refuse("COVER_ANIMATED_FORBIDDEN", "VP8X animation flag")
            if flags & 0x10:
                _refuse("COVER_ALPHA_FORBIDDEN", "VP8X alpha flag")
            width = int.from_bytes(payload[4:7], "little") + 1
            height = int.from_bytes(payload[7:10], "little") + 1
            found = True
        elif kind == b"VP8 " and len(payload) >= 10:
            at = payload.find(b"\x9d\x01\x2a")
            if at < 0:
                _refuse("COVER_DIMENSION_UNREADABLE", "VP8 start code")
            width = int.from_bytes(payload[at + 3:at + 5], "little") & 0x3FFF
            height = int.from_bytes(payload[at + 5:at + 7], "little") & 0x3FFF
            found = True
        elif kind == b"VP8L" and len(payload) >= 5 and payload[0] == 0x2F:
            b1, b2, b3, b4 = payload[1:5]
            width = 1 + ((b1 | (b2 << 8)) & 0x3FFF)
            height = 1 + (((b2 >> 6) | (b3 << 2) | (b4 << 10)) & 0x3FFF)
            found = True
        if found:
            break
        pos = body + length + (length & 1)
    if not found:
        _refuse("COVER_DIMENSION_UNREADABLE", "no VP8/VP8L/VP8X chunk")
    _geometry(width, height)
    return CoverInfo("WEBP", width, height)


def validate_cover_image(data, filename=None):
    """Validate bytes and return :class:`CoverInfo`, or refuse by name.

    Every check here is a header/byte check; Pillow is not asked to open the
    file until :func:`decode_cover_image` has accepted it.
    """
    fmt = sniff_format(data, filename)
    if fmt == "JPEG":
        return _jpeg_info(data)
    if fmt == "PNG":
        return _png_info(data)
    return _webp_info(data)


def decode_cover_image(data, filename=None):
    """Validate, then decode to native RGB rows with the pinned Pillow oracle.

    Returns ``(info, rows)`` where ``rows[y][x] == (r, g, b)``. A decoder
    exception is a named ``COVER_DECODE_FAILED`` refusal, never partial rows.
    """
    info = validate_cover_image(data, filename)
    try:
        with Image.open(io.BytesIO(bytes(data))) as image:
            rgb = image.convert("RGB")
            px = rgb.load()
            rows = [[px[x, y] for x in range(rgb.width)]
                    for y in range(rgb.height)]
    except Exception as ex:  # Pillow's decode errors are many and unstable
        _refuse("COVER_DECODE_FAILED", "%s: %s" % (type(ex).__name__, ex))
    if len(rows) != info.height or any(len(r) != info.width for r in rows):
        _refuse("COVER_DECODE_FAILED", "decoded size disagrees with header")
    return info, rows
