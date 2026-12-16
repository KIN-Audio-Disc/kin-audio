"""Parser and fold tests. Every fixture is built as bytes here; no binaries."""

import base64
import unittest

from src.fold import FoldRefusal, fold
from src.id3 import Id3Refusal, decode_text, parse_id3, strip_id3


def syncsafe(size):
    return bytes([(size >> 21) & 0x7F, (size >> 14) & 0x7F, (size >> 7) & 0x7F, size & 0x7F])


def frame_bytes(fid, payload, version=(2, 3), *, size=None, flags=b"\x00\x00"):
    declared = len(payload) if size is None else size
    if version == (2, 2):
        return fid.encode("ascii") + declared.to_bytes(3, "big") + payload
    if version == (2, 4):
        return fid.encode("ascii") + syncsafe(declared) + flags + payload
    return fid.encode("ascii") + declared.to_bytes(4, "big") + flags + payload


def tag(frames, version=(2, 3), flags=0):
    body = b"".join(frames)
    return b"ID3" + bytes([version[0], version[1], flags]) + syncsafe(len(body)) + body


def text_payload(text, encoding=3):
    if encoding == 0:
        return b"\x00" + text.encode("latin-1")
    if encoding == 1:
        return b"\x01\xff\xfe" + text.encode("utf-16-le")
    if encoding == 2:
        return b"\x02" + text.encode("utf-16-be")
    return b"\x03" + text.encode("utf-8")


def v1_block(title="Ada Étoile", artist="Björk", album="Nocturnes", year="2026",
             comment="note", track=1, genre=17):
    def field(value, width):
        return value.encode("latin-1")[:width].ljust(width, b"\x00")

    return (b"TAG" + field(title, 30) + field(artist, 30) + field(album, 30) +
            year.encode("ascii") + field(comment, 28) + b"\x00" + bytes([track, genre]))


class FoldTest(unittest.TestCase):
    def test_pinned_pairs(self):
        self.assertEqual(fold("Ada Étoile"), "Ada Etoile")
        self.assertEqual(fold("Björk"), "Bjork")
        self.assertEqual(fold("  Nocturnes \t blanche "), "Nocturnes blanche")
        self.assertEqual(fold(""), "")

    def test_empty_fold_refuses(self):
        with self.assertRaises(FoldRefusal) as caught:
            fold("歌")
        self.assertEqual(caught.exception.code, "EMPTY_FOLD")


class Id3ParserTest(unittest.TestCase):
    def test_v23_fields(self):
        payloads = [
            frame_bytes("TIT2", text_payload("Nuit blanche")),
            frame_bytes("TPE1", text_payload("Ada Étoile\x00Björk", 3)),
            frame_bytes("COMM", b"\x03engnote\x00hello"),
            frame_bytes("TXXX", b"\x03mood\x00nocturne"),
        ]
        raw = tag(payloads) + b"\xff\xfb\x90\x00audio"
        doc = parse_id3(raw)
        self.assertEqual(doc.version, (2, 3))
        self.assertFalse(doc.v1)
        self.assertEqual([frame.id for frame in doc.frames],
                         ["TIT2", "TPE1", "COMM", "TXXX"])
        self.assertEqual(doc.frames[1].value, "Ada Étoile\x00Björk".encode("utf-8"))
        self.assertEqual(doc.frames[2].language, "eng")
        self.assertEqual(doc.frames[2].description, "note")
        self.assertEqual(doc.frames[3].description, "mood")
        self.assertEqual(doc.frames[0].base64,
                         base64.b64encode(doc.frames[0].value).decode("ascii"))
        self.assertEqual(doc.v2_end, len(raw) - len(b"\xff\xfb\x90\x00audio"))
        self.assertEqual(strip_id3(raw), b"\xff\xfb\x90\x00audio")

    def test_v24_syncsafe_frame_size(self):
        long_value = "x" * 200
        raw = tag([frame_bytes("TXXX", b"\x03long\x00" + long_value.encode(), (2, 4))], (2, 4))
        doc = parse_id3(raw)
        self.assertEqual(doc.version, (2, 4))
        self.assertEqual(decode_text(doc.frames[0].value, 3), long_value)

    def test_v22_frames(self):
        raw = tag([
            frame_bytes("TT2", text_payload("Nocturnes", 0), (2, 2)),
            frame_bytes("PIC", b"\x00PNG\x03front\x00\x89PNG", (2, 2)),
        ], (2, 2))
        doc = parse_id3(raw)
        self.assertEqual(doc.version, (2, 2))
        self.assertEqual([frame.id for frame in doc.frames], ["TT2", "PIC"])
        self.assertEqual(decode_text(doc.frames[0].value, 0), "Nocturnes")
        self.assertEqual(doc.frames[1].description, "front")
        self.assertEqual(doc.frames[1].value, b"\x89PNG")

    def test_all_text_encodings(self):
        expected = {0: "Café", 1: "Café", 2: "Café", 3: "Café"}
        frames = [frame_bytes("TIT2", text_payload(expected[enc], enc))
                  for enc in (0, 1, 2, 3)]
        doc = parse_id3(tag(frames))
        for frame in doc.frames:
            self.assertEqual(decode_text(frame.value, frame.encoding), expected[frame.encoding])
        self.assertEqual([frame.encoding for frame in doc.frames], [0, 1, 2, 3])

    def test_special_payloads(self):
        image = b"\x89PNG\r\n\x1a\n"
        frames = [
            frame_bytes("TXXX", b"\x03source_ref\x00pica:core:0:1"),
            frame_bytes("COMM", b"\x01eng\xff\xfe" + "cover".encode("utf-16-le") +
                        b"\x00\x00\xff\xfe" + "note".encode("utf-16-le")),
            frame_bytes("APIC", b"\x03image/png\x00\x03front\x00" + image),
            frame_bytes("POPM", b"user@example.com\x00\xfa" + (10).to_bytes(4, "big")),
        ]
        doc = parse_id3(tag(frames))
        txxx, comm, apic, popm = doc.frames
        self.assertEqual((txxx.description, decode_text(txxx.value, 3)),
                         ("source_ref", "pica:core:0:1"))
        self.assertEqual((comm.language, comm.description, decode_text(comm.value, 1)),
                         ("eng", "cover", "note"))
        self.assertEqual((apic.description, apic.value, apic.base64),
                         ("front", image, base64.b64encode(image).decode("ascii")))
        self.assertEqual(popm.description, "user@example.com")
        self.assertEqual(popm.value, b"\xfa" + (10).to_bytes(4, "big"))

    def test_id3v1_synthetic_frames_and_stripping(self):
        raw = b"\xff\xfb" + b"\x00" * 8 + v1_block()
        doc = parse_id3(raw)
        self.assertTrue(doc.v1)
        self.assertEqual(doc.version, (0, 0))
        self.assertEqual([frame.id for frame in doc.frames],
                         ["VTI2", "VTP1", "VALB", "VYER", "VCOM", "VTRK", "VGEN"])
        self.assertEqual(doc.frames[0].value, "Ada Étoile".encode("latin-1"))
        self.assertEqual(doc.frames[4].value, b"note")
        self.assertEqual(doc.frames[6].value, b"Rock")
        self.assertEqual(strip_id3(raw), b"\xff\xfb" + b"\x00" * 8)

    def assert_refusal(self, data, code):
        with self.assertRaises(Id3Refusal) as caught:
            parse_id3(data)
        self.assertEqual(caught.exception.code, code)

    def test_bad_header(self):
        self.assert_refusal(b"ID3", "BAD_HEADER")
        self.assert_refusal(b"ID3\x02\x03\x00" + b"\x80\x00\x00\x00", "BAD_HEADER")
        self.assert_refusal(b"ID3\x02\x03\x08" + syncsafe(0), "BAD_HEADER")

    def test_unsupported_version(self):
        self.assert_refusal(b"ID3\x05\x00\x00" + syncsafe(0), "UNSUPPORTED_VERSION")

    def test_unsupported_flags(self):
        for bit, name in ((0x80, "unsynchronisation"), (0x40, "extended header"),
                          (0x20, "experimental"), (0x10, "footer")):
            with self.assertRaises(Id3Refusal) as caught:
                parse_id3(tag([], flags=bit))
            self.assertEqual(caught.exception.code, "UNSUPPORTED_FLAGS")
            self.assertIn(name, caught.exception.detail)
        self.assert_refusal(tag([frame_bytes("TIT2", text_payload("x"),
                                             flags=b"\x00\x80")]), "UNSUPPORTED_FLAGS")
        self.assert_refusal(tag([frame_bytes("TIT2", text_payload("x"), (2, 4),
                                             flags=b"\x00\x08")]), "UNSUPPORTED_FLAGS")

    def test_bad_frame_size(self):
        self.assert_refusal(tag([frame_bytes("TIT2", b"\x03x", size=0)]), "BAD_FRAME_SIZE")
        raw = (b"ID3\x02\x04\x00" + syncsafe(10) +
               frame_bytes("TIT2", b"\x03x", (2, 4), size=200))
        self.assert_refusal(raw, "BAD_FRAME_SIZE")

    def test_bad_text_encoding(self):
        self.assert_refusal(tag([frame_bytes("TIT2", b"\x09x")]), "BAD_TEXT_ENCODING")
        self.assert_refusal(tag([frame_bytes("TIT2", b"\x01x")]), "BAD_TEXT_ENCODING")
        self.assert_refusal(tag([frame_bytes("TIT2", b"\x03\xff")]), "BAD_TEXT_ENCODING")

    def test_truncated_frame(self):
        self.assert_refusal(tag([frame_bytes("TXXX", b"\x03moodnocturne")]),
                            "TRUNCATED_FRAME")
        raw = b"ID3\x02\x03\x00" + syncsafe(100) + frame_bytes("TIT2", text_payload("x"))
        self.assert_refusal(raw, "TRUNCATED_FRAME")

    def test_bad_frame_id(self):
        self.assert_refusal(tag([frame_bytes("tit2", text_payload("x"))]), "BAD_FRAME_ID")
        self.assert_refusal(tag([b"AB\x00" + (1).to_bytes(4, "big") + b"\x00\x00x"]),
                            "BAD_FRAME_ID")


if __name__ == "__main__":
    unittest.main()
