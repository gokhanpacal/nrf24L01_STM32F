"""Desktop chat window for the nRF24L01 STM32 chat firmware.

Each panel talks to one Nucleo board over its ST-LINK virtual COM port
(115200 8N1). Lines typed here are sent to the board, which forwards them over
the radio; lines the board receives from the other board are shown here.

    python nrf_chat.py              two panels side by side (both boards on this PC)
    python nrf_chat.py --panels 1   one panel
    python nrf_chat.py --connect    connect to the ST-LINK ports right away

Requires PyQt5 (QtSerialPort is included): pip install -r requirements.txt
"""

import argparse
import sys
import time
from collections import deque
from typing import Deque, List, Optional

from PyQt5.QtCore import QIODevice, Qt, QTimer
from PyQt5.QtGui import QColor, QFont
from PyQt5.QtSerialPort import QSerialPort, QSerialPortInfo
from PyQt5.QtWidgets import (
    QApplication, QCheckBox, QComboBox, QHBoxLayout, QLabel, QLineEdit,
    QListView, QListWidget, QListWidgetItem, QMainWindow, QPushButton,
    QSplitter, QVBoxLayout, QWidget,
)

from chat_protocol import (
    MAX_LINE_BYTES, Banner, BoardProtocol, Delivered, HelpText, LineSplitter,
    LinkState, PeerMessage, PeerName, RadioLog, SendFailed, SendRejected, Stats,
    System, Unknown, Verbose, clean_outgoing, utf8_len,
)

BAUD_RATE = 115200
KNOWN_NODES = ("F767ZI", "F334R8")  # node names in radio_app.c
STATS_POLL_MS = 5000
REPORT_TIMEOUT_MS = 5000   # the board reports "delivered" or an error well before this
RETRY_REJECTED_MS = 250    # board was still busy with the previous line
STALE_DATA_S = 0.3         # input dropped right after opening the port
MAX_HISTORY = 2000

COLOR_OWN_BG = QColor("#DCEBFF")
COLOR_PEER_BG = QColor("#E3F6E5")
COLOR_FAIL_BG = QColor("#FDE7EA")
COLOR_TEXT = QColor("#1F2933")
COLOR_FAIL_TEXT = QColor("#B00020")
COLOR_SYSTEM = QColor("#6B7280")
COLOR_RADIO = QColor("#9CA3AF")


def now_str() -> str:
    return time.strftime("%H:%M:%S")


def wrappable(text: str, every: int = 24) -> str:
    """Adds invisible break points to long words: the list only wraps at spaces,
    and one long word would push right-aligned rows out of view."""
    out = []
    run = 0
    for ch in text:
        out.append(ch)
        run = 0 if ch.isspace() else run + 1
        if run >= every:
            out.append("​")  # zero-width space
            run = 0
    return "".join(out)


def is_stlink(info: QSerialPortInfo) -> bool:
    text = (info.description() + " " + info.manufacturer()).lower()
    return "stlink" in text or "st-link" in text or info.vendorIdentifier() == 0x0483


def other_node(name: Optional[str]) -> Optional[str]:
    if name in KNOWN_NODES:
        return KNOWN_NODES[1] if name == KNOWN_NODES[0] else KNOWN_NODES[0]
    return None


class OutMessage:
    """A chat line written by the user, and the list row that shows it."""

    def __init__(self, text: str, item: Optional[QListWidgetItem] = None):
        self.text = text
        self.item = item
        self.time = now_str()
        self.state = "queued"    # shown in the row
        self.detail = "queued"   # shown as tooltip
        self.failed = False


class ChatPanel(QWidget):
    def __init__(self, title: str, parent: Optional[QWidget] = None):
        super().__init__(parent)
        self.default_title = title
        self.port = QSerialPort(self)
        self.port.readyRead.connect(self._on_ready_read)
        self.port.errorOccurred.connect(self._on_port_error)

        self.splitter = LineSplitter()
        self.proto = BoardProtocol()
        self.outbox: Deque[OutMessage] = deque()
        self.current: Optional[OutMessage] = None  # line the board is working on
        self.verbose_on = False
        self.show_next_stats = False
        self.discard_until = 0.0

        self.send_timer = QTimer(self, singleShot=True, timeout=self._pump_outbox)
        self.outcome_timer = QTimer(self, singleShot=True, timeout=self._no_report)
        self.stats_timer = QTimer(self, interval=STATS_POLL_MS,
                                  timeout=lambda: self._send_command("/s"))

        self._build_ui()
        self.refresh_ports()
        self._set_link(None)

    # ---- UI ------------------------------------------------------------------------

    def _build_ui(self) -> None:
        self.port_combo = QComboBox()
        self.port_combo.setMinimumWidth(200)
        self.refresh_btn = QPushButton("Refresh")
        self.refresh_btn.clicked.connect(self.refresh_ports)
        self.connect_btn = QPushButton("Connect")
        self.connect_btn.clicked.connect(self.toggle_connection)

        port_row = QHBoxLayout()
        port_row.addWidget(QLabel("Port:"))
        port_row.addWidget(self.port_combo, 1)
        port_row.addWidget(self.refresh_btn)
        port_row.addWidget(self.connect_btn)

        self.title_label = QLabel(self.default_title)
        title_font = QFont(self.font())
        title_font.setPointSize(title_font.pointSize() + 3)
        title_font.setBold(True)
        self.title_label.setFont(title_font)
        self.link_label = QLabel()
        self.link_label.setTextFormat(Qt.RichText)

        title_row = QHBoxLayout()
        title_row.addWidget(self.title_label, 1)
        title_row.addWidget(self.link_label)

        self.history = QListWidget()
        self.history.setWordWrap(True)
        self.history.setResizeMode(QListView.Adjust)
        self.history.setUniformItemSizes(False)
        self.history.setSpacing(3)
        self.history.setSelectionMode(QListWidget.NoSelection)
        self.history.setFocusPolicy(Qt.NoFocus)
        self.history.setHorizontalScrollBarPolicy(Qt.ScrollBarAlwaysOff)

        self.input = QLineEdit()
        self.input.setPlaceholderText("Type a message and press Enter")
        self.input.returnPressed.connect(self.send_input)
        self.input.textChanged.connect(self._update_counter)
        self.counter_label = QLabel()
        self.counter_label.setMinimumWidth(56)
        self.counter_label.setAlignment(Qt.AlignRight | Qt.AlignVCenter)
        self.send_btn = QPushButton("Send")
        self.send_btn.clicked.connect(self.send_input)

        input_row = QHBoxLayout()
        input_row.addWidget(self.input, 1)
        input_row.addWidget(self.counter_label)
        input_row.addWidget(self.send_btn)

        self.verbose_chk = QCheckBox("Radio log")
        self.verbose_chk.setToolTip("Show every heartbeat and packet (/v on the board)")
        self.verbose_chk.toggled.connect(self._on_verbose_toggled)
        self.raw_chk = QCheckBox("Raw lines")
        self.raw_chk.setToolTip("Also show console lines the app does not recognise")
        self.stats_btn = QPushButton("Stats")
        self.stats_btn.clicked.connect(self._request_stats)
        self.clear_btn = QPushButton("Clear")
        self.clear_btn.clicked.connect(self.clear_history)

        option_row = QHBoxLayout()
        option_row.addWidget(self.verbose_chk)
        option_row.addWidget(self.raw_chk)
        option_row.addStretch(1)
        option_row.addWidget(self.stats_btn)
        option_row.addWidget(self.clear_btn)

        self.stats_label = QLabel("No statistics yet")
        self.stats_label.setStyleSheet("color: #6B7280;")
        self.stats_label.setWordWrap(True)

        layout = QVBoxLayout(self)
        layout.addLayout(port_row)
        layout.addLayout(title_row)
        layout.addWidget(self.history, 1)
        layout.addLayout(input_row)
        layout.addLayout(option_row)
        layout.addWidget(self.stats_label)

        self._update_counter()
        self._update_controls()

    def _update_counter(self) -> None:
        n = utf8_len(clean_outgoing(self.input.text()))
        self.counter_label.setText(f"{n}/{MAX_LINE_BYTES}")
        too_long = n > MAX_LINE_BYTES
        self.counter_label.setStyleSheet("color: #B00020;" if too_long else "color: #6B7280;")
        self.send_btn.setEnabled(self.connected() and not too_long)

    def _update_controls(self) -> None:
        connected = self.connected()
        self.connect_btn.setText("Disconnect" if connected else "Connect")
        self.port_combo.setEnabled(not connected)
        self.refresh_btn.setEnabled(not connected)
        self.input.setEnabled(connected)
        self.verbose_chk.setEnabled(connected)
        self.stats_btn.setEnabled(connected)
        self._update_counter()

    def _set_title(self) -> None:
        own, peer = self.proto.own, self.proto.peer
        own = own or other_node(peer)
        peer = peer or other_node(own)
        if own or peer:
            self.title_label.setText(f"{own or '?'}  ⇄  {peer or '?'}")
        else:
            self.title_label.setText(self.default_title)

    def _set_link(self, up: Optional[bool]) -> None:
        if up is None:
            color, text = "#9CA3AF", "not connected"
        elif up:
            color, text = "#16A34A", "link up"
        else:
            color, text = "#DC2626", "link down"
        self.link_label.setText(f'<span style="color:{color}; font-size:14pt;">●</span> {text}')

    # ---- History -----------------------------------------------------------------------

    def _add_item(self, text: str, fg: QColor, bg: Optional[QColor] = None,
                  align: int = Qt.AlignLeft, small: bool = False,
                  mono: bool = False) -> QListWidgetItem:
        bar = self.history.verticalScrollBar()
        at_bottom = bar.value() >= bar.maximum() - 4

        item = QListWidgetItem(text)
        item.setForeground(fg)
        if bg is not None:
            item.setBackground(bg)
        item.setTextAlignment(int(align | Qt.AlignVCenter))
        font = QFont("Consolas") if mono else QFont(self.history.font())
        if mono or small:
            font.setPointSize(max(font.pointSize() - 1, 7))
        item.setFont(font)
        self.history.addItem(item)

        while self.history.count() > MAX_HISTORY:
            self.history.takeItem(0)
        if at_bottom:
            self.history.scrollToBottom()
        return item

    def add_system(self, text: str) -> None:
        self._add_item(f"{now_str()}  {text}", COLOR_SYSTEM, small=True)

    @staticmethod
    def _out_text(msg: OutMessage) -> str:
        # Plain words, no symbols: glyphs missing from the UI font fall back to
        # another font with a taller line and the second line no longer fits.
        return f"You · {msg.time} · {msg.state}\n{wrappable(msg.text)}"

    def _add_own(self, msg: OutMessage) -> None:
        # Create the row with its final two-line text: the row height is computed now.
        msg.item = self._add_item(self._out_text(msg), COLOR_TEXT, COLOR_OWN_BG, Qt.AlignRight)
        self._set_out_status(msg, msg.state, msg.detail, msg.failed)

    def _set_out_status(self, msg: OutMessage, state: str, detail: str = "",
                        failed: bool = False) -> None:
        msg.state, msg.detail, msg.failed = state, detail or state, failed
        try:
            msg.item.setText(self._out_text(msg))
            msg.item.setToolTip(msg.detail)
            if failed:
                msg.item.setForeground(COLOR_FAIL_TEXT)
                msg.item.setBackground(COLOR_FAIL_BG)
        except RuntimeError:
            return  # the row was trimmed from the history
        self.history.doItemsLayout()  # QListView does not resize rows on text changes

    def clear_history(self) -> None:
        self.history.clear()
        # Messages still on their way keep a row, so their result can be shown.
        for msg in ([self.current] if self.current else []) + list(self.outbox):
            self._add_own(msg)

    # ---- Serial port ------------------------------------------------------------------

    def connected(self) -> bool:
        return self.port.isOpen()

    def refresh_ports(self) -> None:
        current = self.port_combo.currentData()
        self.port_combo.clear()
        for info in QSerialPortInfo.availablePorts():
            label = info.portName()
            desc = info.description().replace("STMicroelectronics ", "")
            if desc:
                label += f"  —  {desc}"
            self.port_combo.addItem(label, info.portName())
            self.port_combo.setItemData(self.port_combo.count() - 1,
                                        info.description(), Qt.ToolTipRole)
        if current:
            self.select_port(current)

    def select_port(self, name: str) -> None:
        idx = self.port_combo.findData(name)
        if idx >= 0:
            self.port_combo.setCurrentIndex(idx)

    def toggle_connection(self) -> None:
        if self.connected():
            self.disconnect_port("Disconnected")
        else:
            self.connect_port()

    def connect_port(self) -> None:
        name = self.port_combo.currentData()
        if not name:
            self.add_system("No serial port selected")
            return
        self.port.setPortName(name)
        self.port.setBaudRate(BAUD_RATE)
        self.port.setDataBits(QSerialPort.Data8)
        self.port.setParity(QSerialPort.NoParity)
        self.port.setStopBits(QSerialPort.OneStop)
        self.port.setFlowControl(QSerialPort.NoFlowControl)
        if not self.port.open(QIODevice.ReadWrite):
            self.add_system(f"Could not open {name}: {self.port.errorString()}")
            return

        self.proto = BoardProtocol()
        self.verbose_on = False
        self._set_verbose_checkbox(False)
        self.add_system(f"Connected to {name}")
        self._update_controls()
        self._set_link(False)
        # The ST-LINK hands over what it buffered while the port was closed:
        # old, often cut lines. Drop them before talking to the board.
        self.discard_until = time.monotonic() + STALE_DATA_S
        QTimer.singleShot(int(STALE_DATA_S * 1000), self._start_session)
        self.input.setFocus()

    def _start_session(self) -> None:
        if not self.connected():
            return
        self.port.clear(QSerialPort.Input)
        self.splitter.reset()
        self.discard_until = 0.0
        # Erase anything typed earlier in another terminal and left unsent,
        # then ask the running board who it is and how the link is.
        self.port.write(b"\b" * MAX_LINE_BYTES)
        self._send_command("/h")
        self._send_command("/s")
        self.stats_timer.start()
        self._pump_outbox()

    def disconnect_port(self, reason: str) -> None:
        self.stats_timer.stop()
        self.send_timer.stop()
        self.outcome_timer.stop()
        if self.port.isOpen():
            self.port.close()
        pending = ([self.current] if self.current else []) + list(self.outbox)
        for msg in pending:
            self._set_out_status(msg, "not sent", "the port was closed", failed=True)
        self.current = None
        self.outbox.clear()
        self.add_system(reason)
        self._set_link(None)
        self._update_controls()

    def _on_port_error(self, error) -> None:
        if error == QSerialPort.NoError:
            return
        if error == QSerialPort.ResourceError and self.port.isOpen():
            self.disconnect_port(f"Port lost: {self.port.errorString()}")

    def _write_line(self, text: str) -> None:
        self.proto.expect_echo(text)
        self.port.write(text.encode("utf-8") + b"\r")

    def _send_command(self, cmd: str) -> None:
        if self.connected():
            self._write_line(cmd)

    def _on_ready_read(self) -> None:
        data = bytes(self.port.readAll())
        if time.monotonic() < self.discard_until:
            return  # stale data from before we connected
        self.feed_serial(data)

    # ---- Sending -------------------------------------------------------------------

    def send_input(self) -> None:
        text = clean_outgoing(self.input.text())
        if not text.strip():
            return
        if not self.connected():
            self.add_system("Not connected")
            return
        if utf8_len(text) > MAX_LINE_BYTES:
            self.add_system(f"Message too long: {utf8_len(text)}/{MAX_LINE_BYTES} bytes")
            return
        self.input.clear()

        if text.startswith("/"):  # firmware command typed by hand
            self.add_system(f"› {text}")
            if text.strip() == "/s":
                self.show_next_stats = True
            self._write_line(text)
            return

        msg = OutMessage(text)
        self._add_own(msg)
        self.outbox.append(msg)
        self._pump_outbox()

    def _pump_outbox(self) -> None:
        if self.current is not None or not self.outbox or not self.connected():
            return
        if time.monotonic() < self.discard_until:
            return  # _start_session() pumps again
        msg = self.outbox.popleft()
        self.current = msg
        self._set_out_status(msg, "sending")
        self._write_line(msg.text)
        self.outcome_timer.start(REPORT_TIMEOUT_MS)

    def _finish_current(self, state: str, detail: str, failed: bool) -> None:
        self.outcome_timer.stop()
        if self.current is not None:
            self._set_out_status(self.current, state, detail, failed)
            self.current = None
        self.send_timer.start(20)

    def _no_report(self) -> None:
        # Older firmware without delivery reports, or the report got lost.
        self._finish_current("sent", "sent, but the board did not report the result", False)

    def _request_stats(self) -> None:
        self.show_next_stats = True
        self._send_command("/s")

    def _on_verbose_toggled(self, checked: bool) -> None:
        if checked != self.verbose_on and self.connected():
            self._send_command("/v")  # the board answers and the checkbox follows

    def _set_verbose_checkbox(self, on: bool) -> None:
        self.verbose_chk.blockSignals(True)
        self.verbose_chk.setChecked(on)
        self.verbose_chk.blockSignals(False)

    # ---- Receiving --------------------------------------------------------------------

    def feed_serial(self, data: bytes) -> None:
        for line in self.splitter.feed(data):
            self.handle_event(self.proto.parse(line), line)

    def handle_event(self, ev, line: str = "") -> None:
        if ev is None:
            return

        if isinstance(ev, PeerMessage):
            self._add_item(f"{ev.sender} · {now_str()}\n{wrappable(ev.text)}", COLOR_TEXT, COLOR_PEER_BG)

        elif isinstance(ev, Delivered):
            if self.current is not None:
                self._finish_current("delivered", f"delivered to {ev.peer}", False)

        elif isinstance(ev, SendRejected):
            if self.current is not None:  # try the same line again shortly
                msg, self.current = self.current, None
                self.outcome_timer.stop()
                self.outbox.appendleft(msg)
                self._set_out_status(msg, "waiting", "the board is still busy with the previous line")
                self.send_timer.start(RETRY_REJECTED_MS)

        elif isinstance(ev, SendFailed):
            if self.current is not None:
                self._finish_current("not delivered", ev.reason, True)
            else:
                self.add_system(ev.reason)

        elif isinstance(ev, Banner):
            self.add_system(f"Board started: {ev.own} ⇄ {ev.peer}")
            if self.current is not None:
                self._finish_current("not delivered", "the board restarted", True)
            self.verbose_on = False
            self._set_verbose_checkbox(False)
            self._set_link(False)
            self._set_title()

        elif isinstance(ev, PeerName):
            self._set_title()

        elif isinstance(ev, LinkState):
            self._set_link(ev.up)
            self.add_system(f"Link {'up' if ev.up else 'lost'} with {ev.peer}")
            self._set_title()

        elif isinstance(ev, Stats):
            self._set_link(ev.link_up)
            self.stats_label.setText(
                f"TX {ev.tx_ok} ok / {ev.tx_fail} failed ({ev.retransmits} retransmits)  ·  "
                f"RX {ev.rx_ok} ok / {ev.rx_lost} lost / {ev.rx_dup} dup  ·  "
                f"chat {ev.chat_sent} sent / {ev.chat_failed} failed / {ev.chat_received} received")
            if self.show_next_stats:
                self.show_next_stats = False
                self.add_system(line[2:])

        elif isinstance(ev, Verbose):
            self.verbose_on = ev.on
            self._set_verbose_checkbox(ev.on)
            self.add_system(f"Radio log {'on' if ev.on else 'off'}")

        elif isinstance(ev, RadioLog):
            if not self.verbose_on:  # board was already in verbose mode when we connected
                self.verbose_on = True
                self._set_verbose_checkbox(True)
            self._add_item(f"{now_str()}  {ev.text}", COLOR_RADIO, mono=True)

        elif isinstance(ev, System):
            self.add_system(ev.text)

        elif isinstance(ev, Unknown):
            if self.raw_chk.isChecked():
                self._add_item(f"{now_str()}  {ev.text}", COLOR_RADIO, mono=True)

        elif isinstance(ev, HelpText):
            pass  # answer to our own "/h" on connect


class MainWindow(QMainWindow):
    def __init__(self, panels: int = 2, auto_connect: bool = False):
        super().__init__()
        self.setWindowTitle("nRF24L01 Chat")
        self.panels: List[ChatPanel] = [ChatPanel(f"Board {i + 1}") for i in range(panels)]

        splitter = QSplitter(Qt.Horizontal)
        for p in self.panels:
            splitter.addWidget(p)
        self.setCentralWidget(splitter)
        self.resize(560 * panels, 640)
        self.statusBar().showMessage("Select each board's ST-LINK port and press Connect (115200 8N1)")

        # Put the ST-LINK ports into the panels, one each.
        stlinks = [i.portName() for i in QSerialPortInfo.availablePorts() if is_stlink(i)]
        for panel, name in zip(self.panels, stlinks):
            panel.select_port(name)
            if auto_connect:
                QTimer.singleShot(0, panel.connect_port)

    def closeEvent(self, event) -> None:
        for p in self.panels:
            if p.connected():
                p.port.close()
        super().closeEvent(event)


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="nRF24L01 chat over the boards' ST-LINK COM ports")
    parser.add_argument("--panels", type=int, choices=(1, 2), default=2,
                        help="number of boards to show (default: 2)")
    parser.add_argument("--connect", action="store_true",
                        help="connect each panel to an ST-LINK port at start")
    args = parser.parse_args(argv)

    QApplication.setAttribute(Qt.AA_EnableHighDpiScaling, True)
    QApplication.setAttribute(Qt.AA_UseHighDpiPixmaps, True)
    app = QApplication(sys.argv[:1])
    win = MainWindow(args.panels, args.connect)
    win.show()
    return app.exec_()


if __name__ == "__main__":
    sys.exit(main())
