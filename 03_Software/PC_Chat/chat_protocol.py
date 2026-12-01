"""Parser for the serial console of the nRF24L01 chat firmware (radio_app.c).

No Qt in here, so it can be tested without a GUI or a board.

The firmware prints text lines ending in "\\r\\n":
    === nRF24L01 chat: F767ZI <-> F334R8 ===      banner after reset
    * link up with F334R8 / * link lost with ...  link status changes
    * link up | TX ok 1 fail 0 ... received 0     answer to "/s"
    * verbose radio log on|off                    answer to "/v"
    * Type a message ... send it to F334R8.       first line of "/h"
    * delivered to F334R8                         the peer ACKed the whole line
    * message not delivered: ...                  a line could not be sent
    F334R8> text                                  line received from the peer
      TX ... / RX ...                             radio log (verbose mode)
It also echoes every character it receives, so the lines we send come back.
"""

import re
import time
from collections import deque
from dataclasses import dataclass
from typing import Deque, List, Optional, Tuple

MAX_LINE_BYTES = 160  # CHAT_LINE_MAX in radio_app.c


# ---- Events ------------------------------------------------------------------

@dataclass
class Banner:
    own: str
    peer: str


@dataclass
class PeerName:
    peer: str


@dataclass
class HelpText:
    text: str


@dataclass
class LinkState:
    up: bool
    peer: str


@dataclass
class Stats:
    link_up: bool
    tx_ok: int
    tx_fail: int
    retransmits: int
    rx_ok: int
    rx_lost: int
    rx_dup: int
    chat_sent: int
    chat_failed: int
    chat_received: int


@dataclass
class Verbose:
    on: bool


@dataclass
class PeerMessage:
    sender: str
    text: str


@dataclass
class Delivered:
    """The line the board accepted last reached the peer (every packet ACKed)."""
    peer: str


@dataclass
class SendRejected:
    """The board refused the line because it is still sending the previous one."""
    reason: str


@dataclass
class SendFailed:
    """The line the board accepted last could not be delivered."""
    reason: str


@dataclass
class System:
    text: str


@dataclass
class RadioLog:
    text: str


@dataclass
class Unknown:
    text: str


# ---- Line splitting ---------------------------------------------------------------

class LineSplitter:
    """Turns raw serial bytes into text lines.

    UTF-8 is decoded per complete line, so a Turkish character split across two
    serial reads is not broken.
    """

    def __init__(self, max_pending: int = 4096):
        self._buf = bytearray()
        self._max_pending = max_pending

    def feed(self, data: bytes) -> List[str]:
        self._buf.extend(data)
        lines = []
        while True:
            idx = self._buf.find(b"\n")
            if idx < 0:
                break
            raw = bytes(self._buf[:idx])
            del self._buf[: idx + 1]
            text = raw.decode("utf-8", errors="replace").rstrip("\r")
            lines.append(text.replace("\b \b", ""))  # echo of erased characters
        if len(self._buf) > self._max_pending:  # no newline for a long time: give up on it
            self._buf.clear()
        return lines

    def reset(self) -> None:
        self._buf.clear()


# ---- Line parsing -------------------------------------------------------------------

_RE_BANNER = re.compile(r"^=== nRF24L01 chat: (\S+) <-> (\S+) ===$")
_RE_LINK_CHANGE = re.compile(r"^\* link (up|lost) with (\S+)$")
_RE_STATS = re.compile(
    r"^\* link (up|down) \| TX ok (\d+) fail (\d+) retransmits (\d+) \| "
    r"RX ok (\d+) lost (\d+) dup (\d+) \| chat sent (\d+) failed (\d+) received (\d+)$"
)
_RE_VERBOSE = re.compile(r"^\* verbose radio log (on|off)$")
_RE_HELP_PEER = re.compile(r"^\* Type a message and press Enter to send it to (\S+)\.$")
_RE_HELP_CMDS = re.compile(r"^\* Commands: .*$")
_RE_DELIVERED = re.compile(r"^\* delivered to (\S+)$")
_RE_REJECTED = re.compile(r"^\* (still sending the previous message.*)$")
_RE_FAILED = re.compile(r"^\* (message not delivered.*|radio not ready, message dropped)$")
_RE_SYSTEM = re.compile(r"^\* (.*)$")
_RE_RADIO_LOG = re.compile(r"^  (TX|RX)\b.*$")
_RE_PEER_MSG = re.compile(r"^([A-Za-z0-9_-]{1,16})> (.*)$")


class BoardProtocol:
    """Classifies console lines of one board and filters out the echo."""

    ECHO_TIMEOUT_S = 3.0

    def __init__(self):
        self.own: Optional[str] = None
        self.peer: Optional[str] = None
        self._echo: Deque[Tuple[str, float]] = deque()

    def expect_echo(self, line: str, now: Optional[float] = None) -> None:
        """Call for every line written to the board, so its echo is dropped."""
        self._echo.append((line, time.monotonic() if now is None else now))

    def _is_echo(self, line: str, now: float) -> bool:
        while self._echo and now - self._echo[0][1] > self.ECHO_TIMEOUT_S:
            self._echo.popleft()
        for i, (text, _) in enumerate(self._echo):
            if text == line:
                for _ in range(i + 1):  # older entries never came back whole
                    self._echo.popleft()
                return True
        return False

    def parse(self, line: str, now: Optional[float] = None):
        """Returns an event object, or None for lines that need no action."""
        now = time.monotonic() if now is None else now

        if not line.strip():
            return None
        if self._is_echo(line, now):
            return None

        m = _RE_BANNER.match(line)
        if m:
            self.own, self.peer = m.group(1), m.group(2)
            return Banner(self.own, self.peer)

        m = _RE_STATS.match(line)
        if m:
            nums = [int(x) for x in m.groups()[1:]]
            return Stats(m.group(1) == "up", *nums)

        m = _RE_LINK_CHANGE.match(line)
        if m:
            self.peer = m.group(2)
            return LinkState(m.group(1) == "up", m.group(2))

        m = _RE_VERBOSE.match(line)
        if m:
            return Verbose(m.group(1) == "on")

        m = _RE_HELP_PEER.match(line)
        if m:
            self.peer = m.group(1)
            return PeerName(self.peer)

        if _RE_HELP_CMDS.match(line):
            return HelpText(line[2:])

        m = _RE_DELIVERED.match(line)
        if m:
            return Delivered(m.group(1))

        m = _RE_REJECTED.match(line)
        if m:
            return SendRejected(m.group(1))

        m = _RE_FAILED.match(line)
        if m:
            return SendFailed(m.group(1))

        m = _RE_SYSTEM.match(line)
        if m:
            return System(m.group(1))

        if _RE_RADIO_LOG.match(line):
            return RadioLog(line.strip())

        m = _RE_PEER_MSG.match(line)
        if m and (self.peer is None or m.group(1) == self.peer):
            if self.peer is None:
                self.peer = m.group(1)
            return PeerMessage(m.group(1), m.group(2))

        # Pieces of our own echo that got split by a message printed in between.
        return Unknown(line)


def clean_outgoing(text: str) -> str:
    """Removes what the firmware would drop anyway (control characters)."""
    return "".join(ch for ch in text if ch >= " " and ch != "\x7f")


def utf8_len(text: str) -> int:
    return len(text.encode("utf-8"))
