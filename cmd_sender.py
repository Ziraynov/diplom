import serial
import serial.tools.list_ports
import threading
import time
import logging
import sys
from pathlib import Path
from queue import Queue, Empty
import tkinter as tk
from tkinter import ttk
import pystray
from pystray import MenuItem as item
from PIL import Image, ImageDraw
from collections import deque
import keyboard
import pyautogui
import pyperclip
from enum import Enum, auto
import ctypes

# ================= LOGGING =================
LOG_FILE = Path("app_log.txt")
logging.basicConfig(
    level=logging.INFO,
    format='[%(asctime)s] %(levelname)s: %(message)s',
    handlers=[
        logging.FileHandler(LOG_FILE, mode='a', encoding='utf-8'),
        logging.StreamHandler()
    ]
)
log = logging.getLogger("BioManager")
HOTKEY = "ctrl+shift+m"


# ================= DEVICE STATE =================
class DeviceState(Enum):
    UNKNOWN = auto()
    CONNECTING = auto()
    INIT = auto()
    SELF_TEST = auto()
    ENROLL_MODE = auto()
    LOCKED = auto()
    WAIT_AUTH = auto()
    TEMP_BLOCK = auto()
    HARD_BLOCK = auto()
    SESSION_ACTIVE = auto()
    SESSION_TIMEOUT = auto()
    ERROR = auto()

    def is_ready(self) -> bool:
        return self == DeviceState.SESSION_ACTIVE

    def is_busy(self) -> bool:
        return self in (
            DeviceState.INIT,
            DeviceState.SELF_TEST,
            DeviceState.WAIT_AUTH,
            DeviceState.CONNECTING,
            DeviceState.UNKNOWN,
        )

    def needs_auth(self) -> bool:
        return self in (DeviceState.LOCKED, DeviceState.SESSION_TIMEOUT)

    def is_blocked(self) -> bool:
        return self in (DeviceState.TEMP_BLOCK, DeviceState.HARD_BLOCK)

    def instruction(self) -> tuple[str, str, str]:
        data = {
            DeviceState.UNKNOWN: (
                "⏳", "Connecting to device...",
                "Please wait while the application\nestablishes connection."
            ),
            DeviceState.CONNECTING: (
                "⏳", "Connecting to device...",
                "Please wait while the application\nestablishes connection."
            ),
            DeviceState.INIT: (
                "⏳", "Device is initializing...",
                "The device is starting up.\nThis usually takes a few seconds."
            ),
            DeviceState.SELF_TEST: (
                "🔬", "Running self-test...",
                "The device is checking its components.\nPlease wait."
            ),
            DeviceState.ENROLL_MODE: (
                "👆", "Fingerprint enrollment required",
                "No fingerprint is registered yet.\n"
                "Place your finger on the sensor\n"
                "to enroll and set up the device."
            ),
            DeviceState.LOCKED: (
                "🔒", "Device is locked",
                "Place your finger on the sensor\n"
                "to authenticate and start a session."
            ),
            DeviceState.WAIT_AUTH: (
                "👆", "Scanning fingerprint...",
                "Keep your finger on the sensor\nuntil authentication completes."
            ),
            DeviceState.TEMP_BLOCK: (
                "⛔", "Temporarily blocked",
                "Too many failed attempts.\n"
                "Please wait for the block to lift,\n"
                "then try authenticating again."
            ),
            DeviceState.HARD_BLOCK: (
                "🚫", "Device is hard-blocked",
                "Maximum failed attempts reached.\n"
                "Use FACTORY_RESET via serial console\n"
                "to recover the device."
            ),
            DeviceState.SESSION_ACTIVE: (
                "✅", "Ready for work",
                "Session is active.\nSelect a record to type credentials."
            ),
            DeviceState.SESSION_TIMEOUT: (
                "🔒", "Session expired",
                "Your session timed out.\n"
                "Place your finger on the sensor\n"
                "to start a new session."
            ),
            DeviceState.ERROR: (
                "❌", "Device error",
                "An error occurred on the device.\n"
                "It will attempt auto-recovery shortly.\n"
                "Check the log for details."
            ),
        }
        return data.get(self, ("❓", "Unknown state", ""))

    def banner_colors(self) -> tuple[str, str]:
        colors = {
            DeviceState.UNKNOWN:         ("#3A3A3A", "#AAAAAA"),
            DeviceState.CONNECTING:      ("#1A3A5C", "#7EC8FF"),
            DeviceState.INIT:            ("#1A3A5C", "#7EC8FF"),
            DeviceState.SELF_TEST:       ("#1A3A5C", "#7EC8FF"),
            DeviceState.ENROLL_MODE:     ("#4A3000", "#FFD070"),
            DeviceState.LOCKED:          ("#3A2000", "#FFB347"),
            DeviceState.WAIT_AUTH:       ("#003A20", "#50E090"),
            DeviceState.TEMP_BLOCK:      ("#4A2000", "#FF8040"),
            DeviceState.HARD_BLOCK:      ("#4A0000", "#FF6060"),
            DeviceState.SESSION_ACTIVE:  ("#003A00", "#60FF60"),
            DeviceState.SESSION_TIMEOUT: ("#3A2000", "#FFB347"),
            DeviceState.ERROR:           ("#4A0000", "#FF6060"),
        }
        return colors.get(self, ("#3A3A3A", "#AAAAAA"))

    def status_text(self) -> str:
        icon, title, _ = self.instruction()
        return f"{icon}  {title}"


_STATE_MAP: dict[str, DeviceState] = {
    "INIT":            DeviceState.INIT,
    "SELF_TEST":       DeviceState.SELF_TEST,
    "CHECK_FIRST_RUN": DeviceState.SELF_TEST,   # ← не INIT! чтобы не триггерить
    "ENROLL_MODE":     DeviceState.ENROLL_MODE,
    "LOCKED":          DeviceState.LOCKED,
    "WAIT_AUTH":       DeviceState.WAIT_AUTH,
    "TEMP_BLOCK":      DeviceState.TEMP_BLOCK,
    "HARD_BLOCK":      DeviceState.HARD_BLOCK,
    "SESSION_ACTIVE":  DeviceState.SESSION_ACTIVE,
    "PROCESS_CMD":     DeviceState.SESSION_ACTIVE,
    "HID_OUTPUT":      DeviceState.SESSION_ACTIVE,
    "SESSION_TIMEOUT": DeviceState.SESSION_TIMEOUT,
    "FACTORY_RESET":   DeviceState.INIT,
    "ERROR_STATE":     DeviceState.ERROR,
}


def parse_device_state(line: str) -> DeviceState | None:
    if "[STATE]" not in line or "->" not in line:
        return None
    raw = line.split("->", 1)[1].strip()
    return _STATE_MAP.get(raw)


# ================= PORT DETECTION =================
def find_device_port() -> str | None:
    ports = list(serial.tools.list_ports.comports())
    return ports[-1].device if ports else None


# ================= WIN32 FOCUS HELPER =================
def _get_foreground_hwnd() -> int:
    return ctypes.windll.user32.GetForegroundWindow()


# ================= DEVICE THREAD =================
class DeviceThread(threading.Thread):

    def __init__(self, queue: Queue):
        super().__init__(daemon=True)
        self.queue   = queue
        self.running = True

        self.ser: serial.Serial | None = None
        self.connected = False
        self._lock     = threading.Lock()

        self.device_state = DeviceState.UNKNOWN

        self._pending_hid  = False
        self._hid_login: str | None = None
        self._hid_pass:  str | None = None

        self._cmd_queue: deque[str] = deque()
        self._waiting_response = False
        self._line_buf = bytearray()

        self._last_send_time: float = 0.0
        self._CMD_TIMEOUT = 15.0

        # ── Re-handshake guard ──────────────────────────────
        # Флаг взводится ТОЛЬКО когда устройство явно написало
        # "Waiting for app connection" — т.е. оно в ST_INIT и ждёт 0xAA.
        # Никаких таймерных триггеров по STATE.
        self._need_rehandshake = False
        self._rehandshake_in_progress = False

    # ── MAIN LOOP ─────────────────────────────────────────────
    def run(self):
        while self.running:
            if not self.connected:
                self._set_state(DeviceState.CONNECTING)
                self._connect()

            if self.connected:
                try:
                    # Проверяем флаг re-handshake в основном цикле
                    # (не в отдельном потоке — безопаснее)
                    with self._lock:
                        need_rhs = self._need_rehandshake
                        if need_rhs:
                            self._need_rehandshake = False

                    if need_rhs and not self._rehandshake_in_progress:
                        self._re_handshake()
                        continue

                    with self._lock:
                        ser = self.ser

                    if ser and ser.in_waiting:
                        data = ser.read(ser.in_waiting)
                        for byte in data:
                            c = chr(byte)
                            if c in ('\n', '\r'):
                                if self._line_buf:
                                    line = self._line_buf.decode(
                                        errors="ignore").strip()
                                    self._line_buf.clear()
                                    if line:
                                        log.info(f"DEVICE: {line}")
                                        self._handle_line(line)
                            else:
                                self._line_buf.append(byte)

                    with self._lock:
                        if (self._waiting_response
                                and self._last_send_time > 0
                                and (time.time() - self._last_send_time)
                                > self._CMD_TIMEOUT):
                            log.warning("Watchdog: cmd timeout, resetting")
                            self._waiting_response = False
                            self._last_send_time   = 0.0
                            self._flush_next()

                    time.sleep(0.02)

                except serial.SerialException as e:
                    log.error(f"Serial error: {e}")
                    self._disconnect()
                except Exception as e:
                    log.error(f"Read error: {e}")
                    time.sleep(0.1)
            else:
                time.sleep(0.5)

    # ── CONNECT ───────────────────────────────────────────────
    def _connect(self):
        port = find_device_port()
        if not port:
            return
        try:
            log.info(f"Opening port {port}")
            self.ser = serial.Serial(port, 9600, timeout=2)
            time.sleep(1)
            self._handshake()
        except Exception as e:
            log.error(f"Connect error: {e}")
            if self.ser:
                try:
                    self.ser.close()
                except Exception:
                    pass
            self.ser = None

    def _handshake(self):
        """Первичный handshake при подключении к порту."""
        if not self.ser:
            return
        try:
            log.info("Sending handshake 0xAA")
            self.ser.reset_input_buffer()
            self.ser.write(b'\xAA')
            self.ser.flush()
            self.ser.timeout = 5
            resp = self.ser.read(1)
            self.ser.timeout = 2
            if resp == b'\xBB':
                log.info("Handshake successful")
                self.connected = True
                self.send("GET_INFO")
                self._line_buf.clear()
                self.queue.put(("info", "Connected"))
            else:
                log.warning(f"Handshake failed: {resp!r}")
                self._disconnect()
        except Exception as e:
            log.error(f"Handshake error: {e}")
            self._disconnect()

    def _re_handshake(self):
        """
        Повторный handshake — ТОЛЬКО когда устройство явно написало
        'Waiting for app connection', т.е. оно в ST_INIT и застряло.

        Алгоритм:
        1. Сбрасываем буферы
        2. Отправляем 0xAA
        3. Ждём 0xBB (до 8 сек — дольше чем первичный, т.к. устройство
           может ещё печатать лог)
        4. При неудаче — НЕ делаем disconnect (устройство могло уйти
           в ENROLL/LOCKED само), просто логируем
        """
        with self._lock:
            if self._rehandshake_in_progress or not self.ser:
                return
            self._rehandshake_in_progress = True
            self._cmd_queue.clear()
            self._waiting_response = False
            self._last_send_time   = 0.0
            self._line_buf.clear()

        log.info("Re-handshake: sending 0xAA")
        try:
            with self._lock:
                if not self.ser:
                    return
                self.ser.reset_input_buffer()
                self.ser.reset_output_buffer()
                self.ser.write(b'\xAA')
                self.ser.flush()

            # Ждём 0xBB — до 8 секунд
            # Пропускаем всё что не 0xBB (устройство может ещё
            # печатать "[INFO] ..." строки)
            deadline = time.time() + 8.0
            got_bb   = False

            while time.time() < deadline:
                with self._lock:
                    ser = self.ser
                if not ser:
                    break
                if ser.in_waiting:
                    b = ser.read(1)
                    if b == b'\xBB':
                        got_bb = True
                        break
                    # Иначе — это текстовый лог, добавляем в буфер строки
                    c = chr(b[0])
                    with self._lock:
                        if c in ('\n', '\r'):
                            if self._line_buf:
                                line = self._line_buf.decode(
                                    errors="ignore").strip()
                                self._line_buf.clear()
                                if line:
                                    log.info(f"DEVICE(rhs): {line}")
                                    self._handle_line(line)
                        else:
                            self._line_buf.append(b[0])
                else:
                    time.sleep(0.05)

            if got_bb:
                log.info("Re-handshake OK — device ready")
                with self._lock:
                    self._line_buf.clear()
                # connected уже True, порт открыт
                self.queue.put(("info", "Device re-connected after reset"))
            else:
                # Устройство не ответило 0xBB.
                # Варианты:
                # а) Устройство уже ушло в ENROLL/LOCKED (не нужен handshake)
                # б) Реальная потеря связи
                # Проверяем: если state уже не INIT — значит (а), всё ок
                if self.device_state not in (
                        DeviceState.INIT, DeviceState.UNKNOWN,
                        DeviceState.CONNECTING):
                    log.info(
                        f"Re-handshake: no 0xBB but state={self.device_state.name}"
                        f" — device already progressed, ignoring"
                    )
                else:
                    log.warning(
                        "Re-handshake: no 0xBB and state=INIT — full reconnect"
                    )
                    self._disconnect_inner()

        except Exception as e:
            log.error(f"Re-handshake error: {e}")
            self._disconnect_inner()
        finally:
            with self._lock:
                self._rehandshake_in_progress = False

    def _disconnect_inner(self):
        """Внутренний disconnect без захвата _lock (уже внутри try)."""
        with self._lock:
            self.connected = False
            if self.ser:
                try:
                    self.ser.close()
                except Exception:
                    pass
                self.ser = None
        self._cmd_queue.clear()
        self._waiting_response = False
        self._last_send_time   = 0.0
        self._line_buf.clear()
        self._set_state(DeviceState.UNKNOWN)

    def _disconnect(self):
        with self._lock:
            self.connected = False
            self._rehandshake_in_progress = False
            if self.ser:
                try:
                    self.ser.close()
                except Exception:
                    pass
                self.ser = None
        self._cmd_queue.clear()
        self._waiting_response = False
        self._last_send_time   = 0.0
        self._line_buf.clear()
        self._set_state(DeviceState.UNKNOWN)

    # ── SEND ──────────────────────────────────────────────────
    def send(self, cmd: str) -> bool:
        with self._lock:
            if not self.connected or not self.ser:
                log.warning(f"Send failed (not connected): {cmd}")
                return False
            display = ("ADD [DATA HIDDEN]"
                       if cmd.upper().startswith("ADD ") else cmd)
            log.info(f"Enqueue: {display}")
            self._cmd_queue.append(cmd)
            if not self._waiting_response:
                self._flush_next()
            return True

    def request_type(self, record_id: int):
        self._pending_hid = True
        self._hid_login   = None
        self._hid_pass    = None
        with self._lock:
            if not self.connected or not self.ser:
                log.warning("request_type: not connected")
                return
            self._cmd_queue.append(f"SELECT_RECORD {record_id}")
            self._cmd_queue.append("TYPE_SELECTED")
            log.info(f"Enqueued SELECT {record_id} + TYPE")
            if not self._waiting_response:
                self._flush_next()

    def _flush_next(self):
        if not self._cmd_queue or not self.connected or not self.ser:
            return
        cmd = self._cmd_queue.popleft()
        display = ("ADD [DATA HIDDEN]"
                   if cmd.upper().startswith("ADD ") else cmd)
        log.info(f"PC -> DEVICE: {display}")
        try:
            self.ser.write((cmd + "\n").encode())
            self.ser.flush()
            self._waiting_response = True
            self._last_send_time   = time.time()
        except Exception as e:
            log.error(f"Send error: {e}")
            self.connected         = False
            self._waiting_response = False
            self._last_send_time   = 0.0

    # ── LINE HANDLER ──────────────────────────────────────────
    def _handle_line(self, line: str):
        # ── Re-handshake ТОЛЬКО по явному тексту ────────────
        # Устройство в ST_INIT печатает эту строку и ждёт 0xAA.
        # Это единственный надёжный триггер.
        if line.startswith("PROTO="):
            log.info(f"Protocol: {line}")
            return

        if line.startswith("FW="):
            log.info(f"Firmware: {line}")
            return

        if line.startswith("MAX_REC="):
            log.info(f"Max records: {line}")
            return
        if ("Waiting for app connection" in line or
                "Waiting for application connection" in line):
            log.info("Device explicitly waiting for handshake")
            with self._lock:
                self._need_rehandshake = True
            return  # не обрабатываем дальше

        if line == "OP_OK" or line == "OP_ERROR":
            with self._lock:
                self._waiting_response = False
                self._last_send_time = 0.0
                self._flush_next()
            return
        if line == "SELECT_ERROR":
            log.warning("Select failed on device")
            self.queue.put(("error", "Record not found"))
            return

        if line == "SELECT_OK":
            return
        new_state = parse_device_state(line)
        if new_state is not None:
            self._set_state(new_state)
            self.queue.put(("info", line))

            # Сбрасываем очередь при блокировке/ошибке
            if new_state in (
                DeviceState.LOCKED,
                DeviceState.SESSION_TIMEOUT,
                DeviceState.ERROR,
                DeviceState.TEMP_BLOCK,
                DeviceState.HARD_BLOCK,
            ):
                with self._lock:
                    log.info("Command queue cleared due to state change")
                    self._cmd_queue.clear()
                    self._waiting_response = False
                    self._last_send_time   = 0.0

            if new_state == DeviceState.SESSION_ACTIVE:
                with self._lock:
                    if not self._waiting_response and self._cmd_queue:
                        self._flush_next()
            return

        if line.startswith("[HID] Login:"):
            self._hid_login = line.split(":", 1)[1].strip()
            return

        if line.startswith("[HID] Pass:"):
            self._hid_pass = line.split(":", 1)[1].strip()
            if self._pending_hid and self._hid_login is not None:
                self._pending_hid = False
                self.queue.put(("hid_ready", {
                    "login": self._hid_login,
                    "pass":  self._hid_pass,
                }))
                self._hid_login = None
                self._hid_pass  = None
            return

        self.queue.put(("info", line))

    def _set_state(self, state: DeviceState):
        if self.device_state != state:
            self.device_state = state
            log.info(f"App state → {state.name}")
            self.queue.put(("state_changed", state))

    def stop(self):
        self.running = False
        self._disconnect()


# ================= RECORD CACHE =================
class RecordCache:
    def __init__(self):
        self._data: dict[int, str]     = {}
        self._incoming: dict[int, str] = {}
        self.loaded:    bool = False
        self.loading:   bool = False
        self._receiving: bool = False

    @property
    def records(self) -> list[tuple[int, str]]:
        return list(self._data.items())

    def __contains__(self, record_id: int) -> bool:
        return record_id in self._data

    def begin_receive(self):
        self._incoming.clear()
        self._receiving = True

    def receive_record(self, record_id: int, service: str):
        if self._receiving:
            self._incoming[record_id] = service

    def commit(self):
        if not self._receiving:
            return [], []
        self._receiving = False
        old, new = self._data, self._incoming
        added   = [(rid, svc) for rid, svc in new.items()
                   if rid not in old or old[rid] != svc]
        removed = [rid for rid in old if rid not in new]
        self._data     = dict(new)
        self._incoming = {}
        self.loaded    = True
        self.loading   = False
        return added, removed

    def invalidate(self):
        self.loaded    = False
        self.loading   = False
        self._receiving = False
        self._incoming.clear()

    def clear_display(self):
        self._data.clear()
        self.invalidate()


# ================= STATE BANNER =================
class StateBanner(tk.Frame):
    def __init__(self, parent, **kwargs):
        super().__init__(parent, **kwargs)
        self._label = tk.Label(
            self, text="", font=("Segoe UI", 10, "bold"),
            pady=8, padx=12, anchor="w"
        )
        self._label.pack(fill="x")

    def update_state(self, state: DeviceState):
        bg, fg = state.banner_colors()
        self.config(bg=bg)
        self._label.config(bg=bg, fg=fg, text=state.status_text())


# ================= QUICK PICK =================
class QuickPick(tk.Toplevel):
    _HINT_BG: dict[str, str] = {
        "⏳": "#1A3A5C", "🔬": "#1A3A5C", "👆": "#003A20",
        "⛔": "#4A2000", "🚫": "#4A0000", "🔒": "#3A2000",
        "❌": "#4A0000", "✅": "#003A00", "❓": "#3A3A3A",
    }

    def __init__(self, parent, records, on_select, device_state):
        super().__init__(parent)
        self._on_select    = on_select
        self._all_records  = records
        self._device_state = device_state
        self._filtered: list[tuple[int, str]] = []
        self.overrideredirect(True)
        self.attributes("-topmost", True)
        self.configure(bg="#252526")
        self._build()
        self._center()
        self.bind("<Escape>", lambda e: self.destroy())
        self.focus_force()

    def _build(self):
        self._build_header()
        if self._device_state.is_ready():
            self._build_search_mode()
        else:
            self._build_hint_mode()

    def _build_header(self):
        bg, fg = self._device_state.banner_colors()
        hdr = tk.Frame(self, bg=bg, padx=8, pady=6)
        hdr.pack(fill="x")
        icon, title, _ = self._device_state.instruction()
        tk.Label(hdr, text=f"{icon}  {title}", bg=bg, fg=fg,
                 font=("Segoe UI", 10, "bold")).pack(side="left")
        lbl = tk.Label(hdr, text="✕", bg=bg, fg=fg,
                       font=("Segoe UI", 11), cursor="hand2")
        lbl.pack(side="right")
        lbl.bind("<Button-1>", lambda _: self.destroy())

    def _build_search_mode(self):
        sf = tk.Frame(self, bg="#2D2D2D", padx=6, pady=6)
        sf.pack(fill="x")
        tk.Label(sf, text="🔍", bg="#2D2D2D", fg="#AAAAAA",
                 font=("Segoe UI", 11)).pack(side="left")
        self._var = tk.StringVar()
        self._var.trace_add("write", lambda *_: self._filter(self._var.get()))
        self._entry = tk.Entry(
            sf, textvariable=self._var, bg="#2D2D2D", fg="white",
            insertbackground="white", relief="flat",
            font=("Segoe UI", 11), bd=0
        )
        self._entry.pack(side="left", fill="x", expand=True, padx=4)
        self._entry.focus_set()
        lf = tk.Frame(self, bg="#252526")
        lf.pack(fill="both", expand=True, padx=4, pady=(0, 4))
        sb = tk.Scrollbar(lf, bg="#3C3C3C")
        sb.pack(side="right", fill="y")
        self._listbox = tk.Listbox(
            lf, bg="#252526", fg="#CCCCCC",
            selectbackground="#094771", selectforeground="white",
            relief="flat", font=("Segoe UI", 10),
            activestyle="none", yscrollcommand=sb.set, height=8, bd=0
        )
        self._listbox.pack(fill="both", expand=True)
        sb.config(command=self._listbox.yview)
        tk.Label(self, text="Enter / Double-click → type  •  Esc → close",
                 bg="#252526", fg="#555555",
                 font=("Segoe UI", 8)).pack(pady=(0, 4))
        self._listbox.bind("<Double-Button-1>", self._confirm)
        self._entry.bind("<Return>", self._confirm)
        self._entry.bind("<Down>", self._move_down)
        self._entry.bind("<Up>", self._move_up)
        self._listbox.bind("<Return>", self._confirm)
        self._filter("")

    def _build_hint_mode(self):
        icon, _, hint = self._device_state.instruction()
        bg, fg = self._device_state.banner_colors()
        icon_bg = self._HINT_BG.get(icon, "#3A3A3A")
        icon_frame = tk.Frame(self, bg=icon_bg, pady=16)
        icon_frame.pack(fill="x")
        tk.Label(icon_frame, text=icon, bg=icon_bg, fg=fg,
                 font=("Segoe UI", 32)).pack()
        hint_frame = tk.Frame(self, bg="#1E1E1E", pady=12, padx=20)
        hint_frame.pack(fill="both", expand=True)
        tk.Label(hint_frame, text=hint, bg="#1E1E1E", fg="#CCCCCC",
                 font=("Segoe UI", 10), justify="center",
                 wraplength=300).pack(expand=True)
        close_btn = tk.Frame(self, bg="#2D2D2D", pady=8)
        close_btn.pack(fill="x")
        tk.Label(close_btn, text="Press Esc to close",
                 bg="#2D2D2D", fg="#666666",
                 font=("Segoe UI", 8)).pack()

    def _filter(self, text: str):
        self._listbox.delete(0, "end")
        self._filtered = []
        for rid, svc in self._all_records:
            if text.lower() in svc.lower():
                self._filtered.append((rid, svc))
                self._listbox.insert("end", f"  {svc}")
        if self._filtered:
            self._listbox.selection_set(0)

    def _move_down(self, _e):
        cur = self._listbox.curselection()
        nxt = (cur[0] + 1) if cur else 0
        if nxt < self._listbox.size():
            self._listbox.selection_clear(0, "end")
            self._listbox.selection_set(nxt)
            self._listbox.see(nxt)

    def _move_up(self, _e):
        cur = self._listbox.curselection()
        prv = (cur[0] - 1) if cur else 0
        if prv >= 0:
            self._listbox.selection_clear(0, "end")
            self._listbox.selection_set(prv)
            self._listbox.see(prv)

    def _confirm(self, _e=None):
        sel = self._listbox.curselection()
        if sel and self._filtered:
            rid, _ = self._filtered[sel[0]]
            self.destroy()
            self._on_select(rid)

    def _center(self):
        w  = 380
        h  = 300 if self._device_state.is_ready() else 260
        sw = self.winfo_screenwidth()
        sh = self.winfo_screenheight()
        self.geometry(f"{w}x{h}+{(sw - w) // 2}+{(sh - h) // 2}")


# ================= UI =================
class UI:

    def __init__(self):
        self.queue  = Queue()
        self.device = DeviceThread(self.queue)
        self.device.start()

        self._target_hwnd: int = 0
        self._mouse_pos_before_popup: tuple[int, int] = (0, 0)
        self._cache  = RecordCache()
        self._pending_action: str | None = None

        self.root = tk.Tk()
        self.root.title("Biometric Password Manager")
        self.root.geometry("600x480")
        self.root.configure(bg="#1E1E1E")
        self.root.protocol("WM_DELETE_WINDOW", self.hide)

        self.setup_style()
        self.build_ui()
        self.setup_tray()
        self.setup_hotkey()
        self.root.after(100, self.process_events)

    # ── TREE ──────────────────────────────────────────────────
    def _apply_diff(self, added, removed):
        item_to_rid = {
            iid: int(self.tree.item(iid)["values"][1])
            for iid in self.tree.get_children()
        }
        for iid, rid in item_to_rid.items():
            if rid in removed:
                self.tree.delete(iid)
        existing = {
            int(self.tree.item(i)["values"][1])
            for i in self.tree.get_children()
        }
        for rid, svc in added:
            if rid not in existing:
                self.tree.insert("", "end", values=(svc, rid))
            else:
                for iid in self.tree.get_children():
                    if int(self.tree.item(iid)["values"][1]) == rid:
                        self.tree.item(iid, values=(svc, rid))
                        break

    def _clear_tree(self):
        self.tree.delete(*self.tree.get_children())

    def _request_list(self):
        if self._cache.loaded or self._cache.loading:
            return
        self._cache.loading = True
        self.device.send("LIST_RECORDS")

    def _force_refresh(self):
        self._cache.invalidate()
        self._cache.loading = True
        self.device.send("LIST_RECORDS")

    # ── STYLE ─────────────────────────────────────────────────
    def setup_style(self):
        s = ttk.Style()
        s.theme_use("clam")
        s.configure("TFrame",   background="#1E1E1E")
        s.configure("TLabel",   background="#1E1E1E", foreground="white")
        s.configure("TButton",  background="#2E2E2E", foreground="white", padding=6)
        s.map("TButton", background=[("active", "#3E3E3E")])
        s.configure("Treeview", background="#2E2E2E", foreground="white",
                    fieldbackground="#2E2E2E", rowheight=26)
        s.configure("Treeview.Heading", background="#3E3E3E", foreground="white")

    # ── BUILD UI ──────────────────────────────────────────────
    def build_ui(self):
        outer = ttk.Frame(self.root)
        outer.pack(fill="both", expand=True)

        self._banner = StateBanner(outer)
        self._banner.pack(fill="x")
        self._banner.update_state(DeviceState.UNKNOWN)

        inner = ttk.Frame(outer)
        inner.pack(fill="both", expand=True, padx=15, pady=10)

        self.tree = ttk.Treeview(inner, columns=("service", "_id"),
                                 displaycolumns=("service",), show="headings")
        self.tree.heading("service", text="Service")
        self.tree.column("service", anchor="w")
        self.tree.pack(fill="both", expand=True, pady=(0, 10))
        self.tree.bind("<Double-Button-1>", self._on_tree_double_click)

        bf = ttk.Frame(inner)
        bf.pack(fill="x")
        ttk.Button(bf, text="Refresh", command=self.refresh).pack(side="left", padx=4)
        ttk.Button(bf, text="Add",     command=self.add_record).pack(side="left", padx=4)
        ttk.Button(bf, text="Delete",  command=self.delete_record).pack(side="left", padx=4)
        ttk.Button(bf, text="Update", command=self.update_record).pack(side="left", padx=4)
        ttk.Label(inner,
                  text=f"Quick pick: {HOTKEY.upper()}  •  Double-click to TYPE",
                  foreground="#666666").pack(anchor="w", pady=(8, 0))

    # ── HOTKEY ────────────────────────────────────────────────
    def setup_hotkey(self):
        keyboard.add_hotkey(HOTKEY, self._hotkey_triggered)

    def _hotkey_triggered(self):
        self._target_hwnd            = _get_foreground_hwnd()
        self._mouse_pos_before_popup = pyautogui.position()
        self.root.after(0, self._open_quick_pick)

    # ── QUICK PICK ────────────────────────────────────────────
    def _open_quick_pick(self):
        state = self.device.device_state
        if state.needs_auth():
            self._pending_action = "quick_pick"
            self.device.send("LIST_RECORDS")
            QuickPick(self.root, [], lambda _: None, state)
            return
        if state.is_busy() or state.is_blocked():
            QuickPick(self.root, [], lambda _: None, state)
            return
        if state.is_ready():
            if not self._cache.loaded:
                self._pending_action = "quick_pick"
                self._request_list()
                QuickPick(self.root, [], lambda _: None, state)
                return
            QuickPick(self.root, self._cache.records,
                      self._on_quick_pick_select, state)

    def _on_quick_pick_select(self, record_id: int):
        self.device.request_type(record_id)

    # ── TREE DOUBLE CLICK ─────────────────────────────────────
    def _on_tree_double_click(self, _event):
        selected = self.tree.selection()
        if not selected:
            return
        rid   = int(self.tree.item(selected[0])["values"][1])
        state = self.device.device_state
        self._target_hwnd            = _get_foreground_hwnd()
        self._mouse_pos_before_popup = pyautogui.position()
        if state.needs_auth():
            self._pending_action = f"type:{rid}"
            self.device.send("LIST_RECORDS")
            return
        if not state.is_ready():
            self._open_quick_pick()
            return
        self.device.request_type(rid)

    # ── HID TYPE ─────────────────────────────────────────────
    def _do_type(self, login, password, target_hwnd, target_pos):
        time.sleep(0.2)
        if target_hwnd:
            ctypes.windll.user32.ShowWindow(target_hwnd, 9)
            ctypes.windll.user32.SetForegroundWindow(target_hwnd)
            time.sleep(0.1)
        x, y = target_pos
        pyautogui.click(x, y)
        time.sleep(0.2)
        pyperclip.copy(login)
        pyautogui.hotkey("ctrl", "v")
        time.sleep(0.15)
        pyautogui.press("tab")
        time.sleep(0.15)
        pyperclip.copy(password)
        pyautogui.hotkey("ctrl", "v")
        time.sleep(0.15)
        pyautogui.press("enter")
        pyperclip.copy("")

    # ── EVENTS ───────────────────────────────────────────────
    def process_events(self):
        try:
            while True:
                event, data = self.queue.get_nowait()

                if event == "state_changed":
                    state: DeviceState = data
                    self._banner.update_state(state)

                    if state in (
                        DeviceState.SESSION_TIMEOUT,
                        DeviceState.LOCKED,
                        DeviceState.TEMP_BLOCK,
                        DeviceState.HARD_BLOCK,
                        DeviceState.UNKNOWN,
                    ):
                        self._cache.invalidate()

                    if state == DeviceState.SESSION_ACTIVE:
                        if (not self._cache.loaded
                                and not self._cache.loading
                                and not self._pending_action):
                            self._request_list()
                        if self._pending_action:
                            action = self._pending_action
                            self._pending_action = None
                            self._dispatch_pending(action)

                elif event == "info":
                    self._parse_record_line(data.strip())

                elif event == "hid_ready":
                    threading.Thread(
                        target=self._do_type,
                        args=(data.get("login", ""), data.get("pass", ""),
                              self._target_hwnd, self._mouse_pos_before_popup),
                        daemon=True
                    ).start()

                elif event in ("error", "device_error"):
                    self._banner.update_state(DeviceState.ERROR)

        except Empty:
            pass
        self.root.after(100, self.process_events)

    # ── DISPATCH PENDING ──────────────────────────────────────
    def _dispatch_pending(self, action: str):
        log.info(f"Dispatching pending: {action}")
        if action == "quick_pick":
            delay = 50 if self._cache.loaded else 800
            self.root.after(delay, self._open_quick_pick)
        elif action.startswith("type:"):
            self.device.request_type(int(action.split(":", 1)[1]))
        elif action == "refresh":
            self._force_refresh()
        elif action == "add":
            self.root.after(50, self._do_add_record)
        elif action.startswith("delete:"):
            self._do_delete(int(action.split(":", 1)[1]))

    # ── RECORD PARSING ────────────────────────────────────────
    def _parse_record_line(self, line: str):
        if "--- Records ---" in line:
            self._cache.begin_receive()
            return
        if "(empty)" in line:
            added, removed = self._cache.commit()
            self._apply_diff(added, removed)
            return
        if line.startswith("[") and "]" in line:
            try:
                be  = line.index("]")
                idx = int(line[1:be].strip())
                svc = line[be + 1:].strip()
                if svc and not svc.startswith("[") and not svc.startswith("-"):
                    self._cache.receive_record(idx, svc)
                    return
            except (ValueError, IndexError):
                pass
        if self._cache._receiving:
            added, removed = self._cache.commit()
            self._apply_diff(added, removed)

    # ── COMMANDS ─────────────────────────────────────────────
    def refresh(self):
        state = self.device.device_state
        if state.needs_auth():
            self._pending_action = "refresh"
            self.device.send("LIST_RECORDS")
            return
        if not state.is_ready():
            self._open_quick_pick()
            return
        self._force_refresh()

    def add_record(self):
        state = self.device.device_state
        if state.needs_auth():
            self._pending_action = "add"
            self.device.send("LIST_RECORDS")
            return
        if not state.is_ready():
            self._open_quick_pick()
            return
        self._do_add_record()

    def _do_add_record(self):
        win = tk.Toplevel(self.root)
        win.title("Add Record")
        win.configure(bg="#1E1E1E")
        win.resizable(False, False)
        entries: dict[str, tk.Entry] = {}
        for i, (label, secret) in enumerate(
                [("Service", False), ("Login", False), ("Password", True)]):
            tk.Label(win, text=label, bg="#1E1E1E", fg="white",
                     font=("Segoe UI", 10)).grid(
                row=i, column=0, sticky="w", padx=10, pady=6)
            e = tk.Entry(win, show="*" if secret else "",
                         bg="#2E2E2E", fg="white",
                         insertbackground="white",
                         font=("Segoe UI", 10), width=24)
            e.grid(row=i, column=1, padx=10, pady=6)
            entries[label] = e

        def save():
            svc   = entries["Service"].get().strip()
            login = entries["Login"].get().strip()
            pwd   = entries["Password"].get()
            if svc and login and pwd:
                if len(svc) > 16 or len(login) > 16 or len(pwd) > 16:
                    log.warning("Input exceeds 16 chars limit")
                    return
                self.device.send(f"ADD {svc} {login} {pwd}")
                self._cache.invalidate()
                self._cache.loading = True
                self.device.send("LIST_RECORDS")
                win.destroy()

        ttk.Button(win, text="Save", command=save).grid(
            row=3, column=1, padx=10, pady=10, sticky="e")

    def update_record(self):
        state = self.device.device_state
        selected = self.tree.selection()
        if not selected:
            return

        rid = int(self.tree.item(selected[0])["values"][1])

        if not state.is_ready():
            self._open_quick_pick()
            return

        win = tk.Toplevel(self.root)
        win.title("Update Record")
        win.configure(bg="#1E1E1E")

        entries = {}
        for i, label in enumerate(["Service", "Login", "Password"]):
            tk.Label(win, text=label, bg="#1E1E1E", fg="white").grid(row=i, column=0)
            e = tk.Entry(win, bg="#2E2E2E", fg="white")
            e.grid(row=i, column=1)
            entries[label] = e

        def save():
            svc = entries["Service"].get().strip()
            login = entries["Login"].get().strip()
            pwd = entries["Password"].get().strip()

            if svc and login and pwd:

                if len(svc) > 16 or len(login) > 16 or len(pwd) > 16:
                    log.warning("Input exceeds 16 chars limit")
                    return

                self.device.send(f"UPDATE_RECORD {rid} {svc} {login} {pwd}")
                self._force_refresh()
                win.destroy()

        ttk.Button(win, text="Save", command=save).grid(row=3, column=1)

    def delete_record(self):
        state    = self.device.device_state
        selected = self.tree.selection()
        if state.needs_auth():
            if selected:
                rid = int(self.tree.item(selected[0])["values"][1])
                self._pending_action = f"delete:{rid}"
                self.device.send("LIST_RECORDS")
            return
        if not state.is_ready():
            self._open_quick_pick()
            return
        if selected:
            self._do_delete(int(self.tree.item(selected[0])["values"][1]))

    def _do_delete(self, rid: int):
        self.device.send(f"DELETE {rid}")
        self._cache.invalidate()
        self._cache.loading = True
        self.device.send("LIST_RECORDS")

    # ── TRAY ──────────────────────────────────────────────────
    def setup_tray(self):
        img = Image.new("RGB", (64, 64), "#1E1E1E")
        d   = ImageDraw.Draw(img)
        d.ellipse((4, 4, 60, 60), fill="#0078D4")
        d.ellipse((20, 14, 44, 38), fill="#1E1E1E")
        d.rectangle((16, 34, 48, 58), fill="#1E1E1E")
        menu = (item("Open", self.show), item("Exit", self.exit))
        self.tray = pystray.Icon("BioManager", img, "BioManager", menu)
        threading.Thread(target=self.tray.run, daemon=True).start()

    def hide(self):   self.root.withdraw()
    def show(self, *_): self.root.deiconify(); self.root.lift()

    def exit(self, *_):
        self.device.stop()
        self.tray.stop()
        self.root.quit()
        sys.exit()

    def run(self):
        self.root.mainloop()


# ================= MAIN =================
if __name__ == "__main__":
    UI().run()