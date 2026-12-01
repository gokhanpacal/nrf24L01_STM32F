"""Tests for chat_protocol.py, using console output in the firmware's format.

    python -m unittest test_chat_protocol.py
"""

import unittest

from chat_protocol import (
    Banner, BoardProtocol, Delivered, HelpText, LineSplitter, LinkState, PeerMessage,
    PeerName, RadioLog, SendFailed, SendRejected, Stats, System, Unknown,
    Verbose, clean_outgoing, utf8_len,
)


class LineSplitterTest(unittest.TestCase):
    def test_crlf_lines_and_partial_tail(self):
        s = LineSplitter()
        self.assertEqual(s.feed(b"* link up with F334R8\r\nF334"), ["* link up with F334R8"])
        self.assertEqual(s.feed(b"R8> selam\r\n"), ["F334R8> selam"])

    def test_utf8_split_between_reads(self):
        s = LineSplitter()
        data = "F334R8> çağrı\r\n".encode("utf-8")
        cut = data.index("ç".encode("utf-8")) + 1  # in the middle of 'ç'
        self.assertEqual(s.feed(data[:cut]), [])
        self.assertEqual(s.feed(data[cut:]), ["F334R8> çağrı"])

    def test_backspace_echo_removed(self):
        s = LineSplitter()
        self.assertEqual(s.feed(b"\b \b\b \b/h\r\n"), ["/h"])


class BoardProtocolTest(unittest.TestCase):
    def setUp(self):
        self.p = BoardProtocol()

    def test_banner_sets_names(self):
        ev = self.p.parse("=== nRF24L01 chat: F767ZI <-> F334R8 ===")
        self.assertEqual(ev, Banner("F767ZI", "F334R8"))
        self.assertEqual((self.p.own, self.p.peer), ("F767ZI", "F334R8"))

    def test_link_changes(self):
        self.assertEqual(self.p.parse("* link up with F334R8"), LinkState(True, "F334R8"))
        self.assertEqual(self.p.parse("* link lost with F334R8"), LinkState(False, "F334R8"))

    def test_stats_line(self):
        line = ("* link up | TX ok 12 fail 1 retransmits 3 | RX ok 11 lost 2 dup 0"
                " | chat sent 4 failed 1 received 5")
        self.assertEqual(self.p.parse(line), Stats(True, 12, 1, 3, 11, 2, 0, 4, 1, 5))

    def test_help_gives_peer_name(self):
        self.assertEqual(self.p.parse("* Type a message and press Enter to send it to F334R8."),
                         PeerName("F334R8"))
        self.assertIsInstance(
            self.p.parse("* Commands: /s statistics, /v verbose radio log on/off, /h help"),
            HelpText)
        self.assertEqual(self.p.peer, "F334R8")

    def test_peer_message_only_from_peer(self):
        self.p.parse("=== nRF24L01 chat: F767ZI <-> F334R8 ===")
        self.assertEqual(self.p.parse("F334R8> selam: nasılsın?"),
                         PeerMessage("F334R8", "selam: nasılsın?"))
        self.assertIsInstance(self.p.parse("someone> hi"), Unknown)

    def test_send_results(self):
        self.assertEqual(self.p.parse("* delivered to F334R8"), Delivered("F334R8"))
        self.assertIsInstance(self.p.parse("* message not delivered: no answer from F334R8"),
                              SendFailed)
        self.assertIsInstance(self.p.parse("* radio not ready, message dropped"), SendFailed)
        self.assertIsInstance(self.p.parse("* still sending the previous message, try again"),
                              SendRejected)

    def test_verbose_and_radio_log(self):
        self.assertEqual(self.p.parse("* verbose radio log on"), Verbose(True))
        self.assertIsInstance(self.p.parse("  TX #5 heartbeat ACK (retransmits 0)"), RadioLog)
        self.assertIsInstance(self.p.parse("  RX: unknown packet ignored"), RadioLog)

    def test_other_star_lines_are_system(self):
        self.assertEqual(self.p.parse("* F334R8 restarted"), System("F334R8 restarted"))

    def test_echo_is_dropped_even_if_it_looks_like_a_message(self):
        self.p.parse("=== nRF24L01 chat: F767ZI <-> F334R8 ===")
        self.p.expect_echo("F334R8> fake", now=0.0)
        self.p.expect_echo("* not a system line", now=0.0)
        self.assertIsNone(self.p.parse("F334R8> fake", now=0.1))
        self.assertIsNone(self.p.parse("* not a system line", now=0.1))

    def test_split_echo_does_not_block_later_echo(self):
        self.p.expect_echo("first line", now=0.0)
        self.p.expect_echo("/s", now=0.0)
        # "first line" came back cut in two by a message printed in between
        self.assertIsInstance(self.p.parse("first", now=0.1), Unknown)
        self.assertIsInstance(self.p.parse("F334R8> hi", now=0.1), PeerMessage)
        self.assertIsInstance(self.p.parse("first line", now=0.1), type(None))
        self.assertIsNone(self.p.parse("/s", now=0.2))

    def test_echo_expectations_expire(self):
        self.p.expect_echo("hello", now=0.0)
        self.assertIsInstance(self.p.parse("hello", now=10.0), Unknown)


class HelpersTest(unittest.TestCase):
    def test_clean_outgoing_drops_control_characters(self):
        self.assertEqual(clean_outgoing("a\tb\x1bc\x7fd"), "abcd")

    def test_utf8_len_counts_bytes(self):
        self.assertEqual(utf8_len("ğüşiöç"), 11)  # 'i' is 1 byte, the others 2


if __name__ == "__main__":
    unittest.main()
