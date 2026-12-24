import errno
import os
import socket
import struct
import sys
import gi
from gi.repository import GLib

SOCKET_PREFIX = "asciiscape-preview-"
RETRY_MS = 600              # reconnect backoff while the daemon is absent
STALL_MS = 2000             # hung-daemon timeout, equivalent to the old stall watchdog
MAX_DIMENSION = 800
MAX_FRAME_PIXELS = 2048 * 2048


class PreviewManager:
    """Client of the running daemon's offscreen preview socket."""

    def __init__(self, on_frame, bounds=None, on_state_change=None, socket_name=None):
        self.on_frame = on_frame
        self.bounds = bounds or {"min_x": 0, "min_y": 0, "max_x": 800, "max_y": 600}
        self.on_state_change = on_state_change
        self.socket_name = socket_name or (SOCKET_PREFIX + str(os.getuid()))
        self.sock = None
        self.watch_id = 0
        self.retry_id = 0
        self.stall_id = 0
        self.active = False
        self.connected = False
        self.bypass = False   # hold-to-compare: plain composite preview request
        self.pending = False
        self.read_buffer = bytearray()
        self.expect_size = 8
        self.frame_w = 0
        self.frame_h = 0
        self._stopped = False
        self._reported_connected = None

    # ---- lifecycle ------------------------------------------------------------------

    def start(self):
        self._stopped = False
        if self.active and self.sock is None:
            self._try_connect()

    def stop(self):
        self._stopped = True
        self.active = False
        if self.retry_id:
            GLib.source_remove(self.retry_id)
            self.retry_id = 0
        self._disconnect(notify=False)

    def set_bypass(self, bypass):
        self.bypass = bool(bypass)
        if self.active and self.connected and not self.pending:
            self._maybe_request()

    def send_pause(self, names):
        """Send a pause control line to the daemon over the preview socket.
        Used for fullscreen auto-pause when the engine runs as the background
        service (whose stdin is not connected to the GUI)."""
        if not self.connected or self.sock is None:
            return False
        data = ("pause " + " ".join(names) + "\n").encode("utf-8")
        off = 0
        try:
            while off < len(data):
                n = self.sock.send(data[off:])
                if n <= 0:
                    return False
                off += n
        except (BlockingIOError, InterruptedError):
            return False
        except OSError:
            self._disconnect()
            return False
        return True

    def set_active(self, active):
        active = bool(active)
        if active == self.active:
            return
        self.active = active
        if self._stopped:
            return
        if active:
            if self.sock is None:
                self._try_connect()
            else:
                self._maybe_request()
        else:
            if self.retry_id:
                GLib.source_remove(self.retry_id)
                self.retry_id = 0

    # ---- connection -----------------------------------------------------------------

    def _notify_state(self, connected):
        if connected == self._reported_connected:
            return
        self._reported_connected = connected
        cb = self.on_state_change
        if cb:
            try:
                cb(connected)
            except Exception as e:
                print(f"Preview state callback failed: {e}", file=sys.stderr)

    def _schedule_retry(self):
        if self._stopped or not self.active or self.connected or self.retry_id:
            return
        self.retry_id = GLib.timeout_add(RETRY_MS, self._retry_cb)

    def _retry_cb(self):
        self.retry_id = 0
        if not self._stopped and self.active and not self.connected:
            self._try_connect()
        return False

    def _try_connect(self):
        if self._stopped or not self.active or self.sock is not None:
            return
        s = None
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.setblocking(False)
            s.connect("\0" + self.socket_name)
        except OSError:
            if s is not None:
                try:
                    s.close()
                except OSError:
                    pass
            self._notify_state(False)
            self._schedule_retry()
            return
        self.sock = s
        self.connected = True
        self.pending = False
        self.read_buffer.clear()
        self.expect_size = 8
        fd = s.fileno()
        self.watch_id = GLib.io_add_watch(
            fd, GLib.PRIORITY_DEFAULT,
            GLib.IOCondition.IN | GLib.IOCondition.HUP | GLib.IOCondition.ERR,
            self._on_io)
        self._notify_state(True)
        self._maybe_request()

    def _disconnect(self, notify=True):
        if self.watch_id:
            GLib.source_remove(self.watch_id)
            self.watch_id = 0
        if self.stall_id:
            GLib.source_remove(self.stall_id)
            self.stall_id = 0
        if self.sock is not None:
            try:
                self.sock.close()
            except OSError:
                pass
            self.sock = None
        self.pending = False
        self.read_buffer.clear()
        self.expect_size = 8
        self.connected = False
        if notify:
            self._notify_state(False)
        if self.active and not self._stopped:
            self._schedule_retry()

    # ---- frame requests -------------------------------------------------------------
    # Pipelined by response: the next request is sent as soon as a frame has
    # been fully received. The daemon's 30 fps preview cap paces frames; no
    # client-side timer sits between frames.

    def _current_bounds(self):
        b = self.bounds() if callable(self.bounds) else self.bounds
        return (int(b["min_x"]), int(b["min_y"]), int(b["max_x"]), int(b["max_y"]))

    def _maybe_request(self):
        if not self.active or not self.connected or self.pending or self.sock is None:
            return
        try:
            min_x, min_y, max_x, max_y = self._current_bounds()
            flag = " 1" if self.bypass else ""
            req = f"frame {min_x} {min_y} {max_x} {max_y} {MAX_DIMENSION}{flag}\n".encode()
            sent = self.sock.send(req)
            if sent != len(req):
                raise OSError("short preview request write")
        except OSError:
            self._disconnect()
            return
        self.pending = True
        if self.stall_id:
            GLib.source_remove(self.stall_id)
        self.stall_id = GLib.timeout_add(STALL_MS, self._on_stall)

    def _on_stall(self):
        self.stall_id = 0
        if self.pending:
            self._disconnect()
        return False

    # ---- frame reads ----------------------------------------------------------------

    def _on_io(self, fd, condition):
        if self.sock is None:
            return False
        try:
            data = self.sock.recv(262144)
            if not data:
                self._disconnect()
                return False
            self.read_buffer.extend(data)
            while True:
                if self.expect_size == 8:
                    if len(self.read_buffer) >= 8:
                        w, h = struct.unpack_from("<II", self.read_buffer, 0)
                        if w == 0 or h == 0 or w * h > MAX_FRAME_PIXELS:
                            raise ValueError(f"invalid preview frame size {w}x{h}")
                        self.frame_w, self.frame_h = w, h
                        self.expect_size = w * h * 4
                        del self.read_buffer[:8]
                    else:
                        break
                if len(self.read_buffer) >= self.expect_size:
                    frame_data = bytes(self.read_buffer[:self.expect_size])
                    del self.read_buffer[:self.expect_size]
                    self.expect_size = 8
                    self.pending = False
                    if self.stall_id:
                        GLib.source_remove(self.stall_id)
                        self.stall_id = 0
                    cb = self.on_frame
                    if cb:
                        try:
                            cb(self.frame_w, self.frame_h, frame_data)
                        except Exception as e:
                            print(f"Preview frame rejected: {e}", file=sys.stderr)
                    if self.active and self.connected and not self.pending:
                        self._maybe_request()
                else:
                    break
        except (BlockingIOError, InterruptedError):
            pass
        except (ConnectionResetError, BrokenPipeError, ConnectionAbortedError):
            self._disconnect()
            return False
        except OSError as e:
            if e.errno in (errno.ECONNRESET, errno.EPIPE, errno.ENOTCONN, errno.ECONNREFUSED):
                self._disconnect()
                return False
            print(f"Preview read failed: {e}", file=sys.stderr)
            self._disconnect()
            return False
        except Exception as e:
            print(f"Preview read failed: {e}", file=sys.stderr)
            self._disconnect()
            return False
        if condition & (GLib.IOCondition.HUP | GLib.IOCondition.ERR) and self.connected:
            # Process pending data first; the next read sees EOF if the daemon closed.
            pass
        return self.connected
