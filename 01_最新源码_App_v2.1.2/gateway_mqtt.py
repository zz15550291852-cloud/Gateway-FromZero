"""MQTT 教学接收窗口。窗口管理本地 Broker，订阅者通过真正的 MQTT 连接收数据。

运行 .venv-mqtt/Scripts/python.exe gateway_mqtt.py
--broker 仅供本窗口启动后台 Broker，也可用于命令行联调。
"""

import argparse
import asyncio
from datetime import datetime, timezone, timedelta
import logging
from pathlib import Path
import queue
import re
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import tkinter as tk
from tkinter import ttk, scrolledtext, filedialog
import zlib

from gateway_host import temperature_to_x10

HOST = "192.168.10.100"
PORT = 1883
TOPIC = "gw/01/telemetry"
COMMAND_TOPIC = "gw/01/cmd"
STATUS_TOPIC = "gw/01/status"

OTA_PORT = 6000
OTA_APP_ADDR = 0x08010000
OTA_APP_MAX_SIZE = 512 * 1024
OTA_MIN_IMAGE_SIZE = 1024
OTA_CHUNK_SIZE = 256
OTA_MAX_RECONNECTS = 5
OTA_TOTAL_TIMEOUT_S = 120.0

OTA_MAGIC_REQ = b"OTAR"
OTA_MAGIC_HDR = b"OTAH"
OTA_MAGIC_GET = b"GETC"
OTA_MAGIC_DATA = b"DATA"
OTA_MAGIC_DONE = b"DONE"
OTA_MAGIC_FAIL = b"FAIL"


def parse_ota_version(text: str) -> int:
    """解析 X.Y.Z 格式的固件版本号并编码为 24-bit 整型。"""
    parts_raw = text.strip().split(".")
    if len(parts_raw) != 3 or not all(p.isascii() and p.isdecimal() for p in parts_raw):
        raise ValueError(f"版本号格式应为 X.Y.Z（例如 1.1.2），收到: {text!r}")
    parts = [int(p) for p in parts_raw]
    if any(p < 0 or p > 255 for p in parts):
        raise ValueError(f"版本号各段须在 0~255 之间，收到: {text!r}")
    return (parts[0] << 16) | (parts[1] << 8) | parts[2]


def validate_ota_bin(data: bytes) -> tuple[int, int]:
    """校验 App .bin 固件长度及向量表（拦截 Bootloader 或合并镜像）。"""
    if len(data) < OTA_MIN_IMAGE_SIZE or len(data) > OTA_APP_MAX_SIZE:
        raise ValueError(
            f"固件长度 {len(data)} 字节超出允许范围 [{OTA_MIN_IMAGE_SIZE}, {OTA_APP_MAX_SIZE}]"
        )
    sp, reset = struct.unpack_from("<II", data, 0)
    if not (0x20000400 <= sp <= 0x20020000 and (sp & 0x3) == 0):
        raise ValueError(f"固件主栈指针 SP 非法: 0x{sp:08X}（可能不是有效的 STM32F407 固件）")
    if not (OTA_APP_ADDR <= reset < OTA_APP_ADDR + OTA_APP_MAX_SIZE and (reset & 0x1) == 1):
        raise ValueError(
            f"固件入口地址 Reset=0x{reset:08X} 不在 App 分区 (0x08010000+)，"
            "请勿选择 Bootloader 或 factory_merged.bin"
        )
    return sp, reset


def guess_version_from_filename(path: Path) -> str | None:
    """尝试从文件名（如 ota_v1_1_1.bin）中提取 X.Y.Z 版本号。"""
    match = re.search(r"v(\d+)[._](\d+)[._](\d+)", path.name, re.IGNORECASE)
    if not match:
        return None
    parts = [int(g) for g in match.groups()]
    if any(p < 0 or p > 255 for p in parts):
        return None
    return f"{parts[0]}.{parts[1]}.{parts[2]}"


def recv_exact(
    conn: socket.socket,
    size: int,
    cancel_event: threading.Event,
    deadline: float | None = None,
) -> bytes:
    """分片超时接收定长字节流，确保可及时响应取消或总超时。"""
    conn.settimeout(0.5)
    buf = bytearray()
    while len(buf) < size:
        if cancel_event.is_set():
            raise InterruptedError("用户取消 OTA")
        if deadline is not None and time.monotonic() >= deadline:
            raise TimeoutError("OTA 推送总超时")
        try:
            chunk = conn.recv(size - len(buf))
        except socket.timeout:
            continue
        if not chunk:
            raise ConnectionError("对端关闭连接")
        buf.extend(chunk)
    return bytes(buf)


def build_ota_header(version: int, image_data: bytes) -> bytes:
    """构造 24 字节 OtaNetHeader 固件头报文。"""
    image_crc = zlib.crc32(image_data) & 0xFFFFFFFF
    body = struct.pack("<4sIIII", OTA_MAGIC_HDR, version, len(image_data), image_crc, OTA_CHUNK_SIZE)
    hdr_crc = zlib.crc32(body) & 0xFFFFFFFF
    return body + struct.pack("<I", hdr_crc)


async def run_broker(host, stop_file=None):
    from amqtt.broker import Broker

    # 仅监听实验用有线网卡，匿名连接。本阶段无持久化、账号和 TLS。
    broker = Broker({
        "listeners": {"default": {"type": "tcp", "bind": f"{host}:{PORT}"}},
        "plugins": {
            "amqtt.plugins.authentication.AnonymousAuthPlugin": {
                "allow_anonymous": True
            }
        },
    })
    await broker.start()
    try:
        while stop_file is None or not Path(stop_file).exists():
            await asyncio.sleep(0.2)
    finally:
        await broker.shutdown()


class MqttWindow:
    def __init__(self, root):
        import paho.mqtt.client as mqtt

        self.root = root
        self.broker = None
        self.log_file = None
        self.broker_directory = None
        self.events = queue.Queue(maxsize=2000)
        self.count = 0
        self.mqtt_ready = False
        self.ota_running = False
        self.ota_cancel_event = threading.Event()
        self.ota_thread = None
        root.title("网关 MQTT · 数据上报与远程 OTA")
        root.geometry("920x620")
        frame = ttk.Frame(root, padding=14)
        frame.pack(fill="both", expand=True)
        ttk.Label(frame, text=f"Broker {HOST}:{PORT}    主题 {TOPIC}").pack(anchor="w")
        self.state = tk.StringVar(value="等待 Broker 启动")
        ttk.Label(frame, textvariable=self.state).pack(anchor="w", pady=8)
        buttons = ttk.Frame(frame)
        buttons.pack(fill="x")
        ttk.Button(buttons, text="启动 Broker", command=self.start_broker).pack(side="left")
        ttk.Button(buttons, text="停止 Broker", command=self.stop_broker).pack(side="left", padx=8)
        self.status_button = ttk.Button(buttons, text="查询板子状态",
                                        command=self.request_status, state="disabled")
        self.status_button.pack(side="left")
        self.version_button = ttk.Button(buttons, text="查询固件版本",
                                         command=self.request_version, state="disabled")
        self.version_button.pack(side="left", padx=(8, 0))
        self.sync_time_button = ttk.Button(buttons, text="立即校时",
                                           command=self.sync_time_now, state="disabled")
        self.sync_time_button.pack(side="left", padx=(8, 0))
        self.auto_sync_time = tk.BooleanVar(value=True)
        ttk.Checkbutton(buttons, text="连接后自动校时",
                        variable=self.auto_sync_time).pack(side="left", padx=(8, 0))
        settings = ttk.Frame(frame)
        settings.pack(fill="x", pady=10)
        ttk.Label(settings, text="采集周期（1000–10000 毫秒）").pack(side="left")
        self.period = tk.StringVar(value="3000")
        ttk.Entry(settings, textvariable=self.period, width=8).pack(side="left", padx=8)
        self.period_button = ttk.Button(settings, text="设置采集周期",
                                        command=self.set_period, state="disabled")
        self.period_button.pack(side="left")
        thresholds = ttk.Frame(frame)
        thresholds.pack(fill="x", pady=(0, 10))
        self.on_temp = tk.StringVar(value="31.0")
        self.off_temp = tk.StringVar(value="30.5")
        for label, variable in (("吸合温度（°C）", self.on_temp), ("断开温度（°C）", self.off_temp)):
            ttk.Label(thresholds, text=label).pack(side="left")
            ttk.Entry(thresholds, textvariable=variable, width=8).pack(side="left", padx=8)
        self.threshold_button = ttk.Button(thresholds, text="设置温度阈值",
                                           command=self.set_thresholds, state="disabled")
        self.threshold_button.pack(side="left")
        relay = ttk.Frame(frame)
        relay.pack(fill="x", pady=(0, 10))
        ttk.Label(relay, text="继电器").pack(side="left", padx=(0, 8))
        self.command_buttons = [
            self.status_button,
            self.version_button,
            self.sync_time_button,
            self.period_button,
            self.threshold_button,
        ]
        for label, command in (("吸合", "RELAY ON"), ("断开", "RELAY OFF"),
                               ("恢复自动", "RELAY AUTO")):
            button = ttk.Button(relay, text=label, state="disabled",
                                command=lambda command=command: self.send_command(command))
            button.pack(side="left", padx=(0, 8))
            self.command_buttons.append(button)

        ota_frame = ttk.LabelFrame(frame, text="远程 OTA 升级（TCP 6000）", padding=8)
        ota_frame.pack(fill="x", pady=(0, 10))
        ota_row1 = ttk.Frame(ota_frame)
        ota_row1.pack(fill="x", pady=(0, 6))
        default_bin = Path(__file__).resolve().parent / "Debug" / "Gateway_FromZero.bin"
        self.ota_bin_path = tk.StringVar(value=str(default_bin) if default_bin.is_file() else "")
        ttk.Label(ota_row1, text="固件(.bin)").pack(side="left")
        ttk.Entry(ota_row1, textvariable=self.ota_bin_path).pack(side="left", fill="x", expand=True, padx=8)
        ttk.Button(ota_row1, text="选择文件...", command=self.choose_ota_bin).pack(side="left", padx=(0, 10))
        ttk.Label(ota_row1, text="版本号").pack(side="left")
        self.ota_version = tk.StringVar(value="2.0.0")
        ttk.Entry(ota_row1, textvariable=self.ota_version, width=9).pack(side="left", padx=(6, 0))

        ota_row2 = ttk.Frame(ota_frame)
        ota_row2.pack(fill="x")
        self.ota_start_button = ttk.Button(ota_row2, text="一键远程 OTA",
                                           command=self.start_ota, state="disabled")
        self.ota_start_button.pack(side="left")
        self.ota_cancel_button = ttk.Button(ota_row2, text="取消 OTA",
                                            command=self.cancel_ota, state="disabled")
        self.ota_cancel_button.pack(side="left", padx=8)
        self.ota_progress = ttk.Progressbar(ota_row2, orient="horizontal", length=260,
                                            mode="determinate", maximum=100)
        self.ota_progress.pack(side="left", padx=(4, 10))
        self.ota_status_text = tk.StringVar(value="空闲")
        ttk.Label(ota_row2, textvariable=self.ota_status_text).pack(side="left")

        self.text = scrolledtext.ScrolledText(frame, height=18, wrap="word", state="disabled")
        self.text.pack(fill="both", expand=True)
        self.client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2,
                                  client_id=f"gateway-viewer-{time.time_ns()}")
        self.client.on_connect = self.on_connect
        self.client.on_subscribe = self.on_subscribe
        self.client.on_disconnect = self.on_disconnect
        self.client.on_message = self.on_message
        self.client.reconnect_delay_set(min_delay=1, max_delay=5)
        self.client.connect_async(HOST, PORT, keepalive=30)
        self.client.loop_start()
        self.start_broker()
        root.protocol("WM_DELETE_WINDOW", self.close)
        root.after(100, self.poll)

    def emit(self, kind, text):
        # Paho 回调在后台线程中运行，用队列把 UI 更新交给 Tk 主线程。
        try:
            self.events.put_nowait((kind, text))
        except queue.Full:
            pass

    def on_connect(self, client, userdata, flags, reason, properties):
        if reason.is_failure:
            self.emit("state", f"连接被拒绝 {reason}")
        else:
            client.subscribe([(TOPIC, 1), (STATUS_TOPIC, 0)])

    def on_subscribe(self, client, userdata, mid, reasons, properties):
        if len(reasons) == 2 and all(not reason.is_failure for reason in reasons):
            self.emit("ready", "已订阅温湿度和状态回复")
        else:
            self.emit("state", "订阅失败")

    def on_disconnect(self, client, userdata, flags, reason, properties):
        self.emit("state", "订阅连接断开，等待 Broker 恢复后自动重连")

    def on_message(self, client, userdata, message):
        kind = "reply" if message.topic == STATUS_TOPIC else "data"
        self.emit(kind, message.payload.decode("utf-8", errors="replace").strip())

    def request_status(self):
        self.send_command("STATUS")

    def request_version(self):
        self.send_command("VERSION")

    def sync_time_now(self):
        self.send_command(f"TIME {int(time.time())}")

    def choose_ota_bin(self):
        initial_dir = Path(__file__).resolve().parent / "Debug"
        if not initial_dir.is_dir():
            initial_dir = Path(__file__).resolve().parent
        selected = filedialog.askopenfilename(
            parent=self.root,
            title="选择 App 升级固件 (.bin)",
            initialdir=str(initial_dir),
            filetypes=[("固件镜像 (*.bin)", "*.bin"), ("所有文件 (*.*)", "*.*")],
        )
        if not selected:
            return
        path = Path(selected)
        self.ota_bin_path.set(str(path))
        guessed = guess_version_from_filename(path)
        if guessed:
            self.ota_version.set(guessed)

    def start_ota(self):
        if self.ota_running:
            self.append("当前已有 OTA 任务正在进行。")
            return
        if not self.mqtt_ready:
            self.append("Broker 尚未连接就绪，请等待订阅成功后重试。")
            return
        raw_path = self.ota_bin_path.get().strip()
        if not raw_path:
            self.append("请先选择要升级的 App .bin 固件文件。")
            return
        image_path = Path(raw_path)
        if not image_path.is_file():
            self.append(f"找不到固件文件: {image_path}")
            return
        try:
            ver_text = self.ota_version.get().strip()
            version_int = parse_ota_version(ver_text)
            image_data = image_path.read_bytes()
            sp, reset = validate_ota_bin(image_data)
        except (OSError, ValueError) as exc:
            self.append(f"OTA 固件校验失败: {exc}")
            return

        self.ota_running = True
        self.ota_cancel_event.clear()
        self.ota_start_button.configure(state="disabled")
        self.ota_cancel_button.configure(state="normal")
        self.ota_progress["value"] = 0
        self.ota_status_text.set("准备监听 6000 端口...")
        self.append(
            f"[OTA] 载入 {image_path.name} (v{ver_text}, {len(image_data)} B, "
            f"SP=0x{sp:08X}, Reset=0x{reset:08X})"
        )
        self.ota_thread = threading.Thread(
            target=self._run_ota_worker,
            args=(image_path, image_data, version_int, ver_text),
            daemon=True,
        )
        self.ota_thread.start()

    def cancel_ota(self):
        if self.ota_running and not self.ota_cancel_event.is_set():
            self.ota_cancel_event.set()
            self.append("[OTA] 正在取消 OTA 推送...")

    def _handle_ota_client(
        self,
        conn: socket.socket,
        addr,
        image_data: bytes,
        version_int: int,
        deadline: float,
    ) -> str:
        total = len(image_data)
        self.emit("ota_log", f"[OTA] 板子已连接 {addr[0]}:{addr[1]}，开始传输...")
        try:
            req = recv_exact(conn, 4, self.ota_cancel_event, deadline)
            if req != OTA_MAGIC_REQ:
                raise ValueError(f"非法握手头: {req!r}")
            conn.sendall(build_ota_header(version_int, image_data))

            while True:
                cmd = recv_exact(conn, 4, self.ota_cancel_event, deadline)
                if cmd == OTA_MAGIC_DONE:
                    self.emit("ota_progress", (100.0, "下载完成，等待板子重启刷写..."))
                    self.emit(
                        "ota_log",
                        "[OTA] 下载完成 (100%)！板子正在重启并由 Bootloader 刷写新固件（约 40 秒），"
                        "重新上线跑满 15 秒后自动转正，届时可点击「查询固件版本」确认。",
                    )
                    return "done"
                if cmd == OTA_MAGIC_FAIL:
                    self.emit("ota_log", "[OTA] 收到 FAIL，板子校验失败或主动中止。")
                    return "fail"
                if cmd != OTA_MAGIC_GET:
                    raise ValueError(f"未知请求指令: {cmd!r}")

                offset, length = struct.unpack(
                    "<II", recv_exact(conn, 8, self.ota_cancel_event, deadline)
                )
                if length == 0 or length > OTA_CHUNK_SIZE or offset + length > total:
                    raise ValueError(f"非法块请求: offset={offset}, length={length}")

                payload = image_data[offset:offset + length]
                chunk_crc = zlib.crc32(payload) & 0xFFFFFFFF
                pkt = struct.pack("<4sII", OTA_MAGIC_DATA, offset, chunk_crc) + payload
                conn.sendall(pkt)

                done_bytes = offset + length
                if done_bytes == total or (offset // OTA_CHUNK_SIZE) % 4 == 0:
                    pct = done_bytes * 100.0 / total
                    self.emit("ota_progress", (pct, f"{pct:.1f}% ({done_bytes}/{total} B)"))
        except InterruptedError:
            return "cancel"
        except TimeoutError as exc:
            self.emit("ota_log", f"[OTA] {exc}")
            return "timeout"
        except (ConnectionError, OSError, ValueError) as exc:
            self.emit("ota_log", f"[OTA] 连接断开 ({exc})，等待板子断点重连...")
            return "disconnect"

    def _run_ota_worker(
        self,
        image_path: Path,
        image_data: bytes,
        version_int: int,
        version_text: str,
    ):
        srv = None
        ok = False
        try:
            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind((HOST, OTA_PORT))
            srv.listen(1)
            srv.settimeout(0.5)
        except OSError as exc:
            self.emit("ota_log", f"[OTA] 无法监听 {HOST}:{OTA_PORT}: {exc}")
            if srv is not None:
                srv.close()
            self.emit("ota_done", False)
            return

        try:
            self.emit("ota_progress", (0.0, f"监听 {OTA_PORT} 端口，等待板子连接..."))
            self.emit("ota_trigger", f"OTA {OTA_PORT}")
            reconnects = 0
            deadline = time.monotonic() + OTA_TOTAL_TIMEOUT_S

            while time.monotonic() < deadline:
                if self.ota_cancel_event.is_set():
                    self.emit("ota_log", "[OTA] 已取消本次 OTA 推送。")
                    break
                try:
                    conn, addr = srv.accept()
                except socket.timeout:
                    continue
                with conn:
                    status = self._handle_ota_client(conn, addr, image_data, version_int, deadline)
                if status == "done":
                    ok = True
                    break
                if status in ("fail", "cancel", "timeout"):
                    if status == "cancel":
                        self.emit("ota_log", "[OTA] 已取消本次 OTA 推送。")
                    break
                reconnects += 1
                if reconnects > OTA_MAX_RECONNECTS:
                    self.emit("ota_log", f"[OTA] 超过最大重连次数 ({OTA_MAX_RECONNECTS})，中止推送。")
                    break
                self.emit("ota_progress", (None, f"等待断点重连 ({reconnects}/{OTA_MAX_RECONNECTS})..."))
            else:
                self.emit("ota_log", f"[OTA] 推送总超时 ({int(OTA_TOTAL_TIMEOUT_S)}s)，已中止。")
        finally:
            srv.close()
            self.emit("ota_done", ok)

    def set_period(self):
        value = self.period.get().strip()
        if not (4 <= len(value) <= 5 and value.isascii() and value.isdecimal()
                and 1000 <= int(value) <= 10000):
            self.append("请输入 1000 到 10000 之间的整数毫秒数。")
            return
        self.send_command(f"PERIOD {int(value)}")

    def send_command(self, command):
        result = self.client.publish(COMMAND_TOPIC, command, qos=0)
        if result.rc == 0:
            self.append(f"已发送 {command}，等待板子回复。")
        else:
            self.append(f"{command} 发送失败，请等 Broker 连接恢复。")

    def set_thresholds(self):
        try:
            on = temperature_to_x10(self.on_temp.get())
            off = temperature_to_x10(self.off_temp.get())
        except ValueError:
            self.append("请输入温度，最多保留一位小数。")
            return
        if not -400 <= off < on <= 800:
            self.append("温度范围为 -40.0～80.0°C，吸合温度须高于断开温度。")
            return
        self.send_command(f"THRESH {on} {off}")

    def append(self, text):
        self.text.configure(state="normal")
        self.text.insert("end", time.strftime("%H:%M:%S ") + text + "\n")
        if int(self.text.index("end-1c").split(".")[0]) > 160:
            self.text.delete("1.0", "2.0")
        self.text.see("end")
        self.text.configure(state="disabled")

    def start_broker(self):
        if self.broker is not None and self.broker.poll() is None:
            return
        try:
            with socket.create_connection((HOST, PORT), timeout=0.3):
                self.append("1883 端口已有服务，使用现有 Broker，停止按钮不会关闭外部服务。")
                return
        except OSError:
            pass
        if self.log_file:
            self.log_file.close()
        log_path = Path(tempfile.gettempdir()) / "gateway-mqtt-broker.log"
        self.log_file = log_path.open("w", encoding="utf-8")
        if self.broker_directory:
            self.broker_directory.cleanup()
        self.broker_directory = tempfile.TemporaryDirectory(prefix="gateway-broker-")
        self.stop_file = Path(self.broker_directory.name) / "stop"
        self.broker = subprocess.Popen(
            [sys.executable, str(Path(__file__).resolve()), "--broker",
             "--stop-file", str(self.stop_file)],
            stdout=self.log_file, stderr=subprocess.STDOUT,
            creationflags=subprocess.CREATE_NO_WINDOW if sys.platform == "win32" else 0,
        )
        self.append("正在启动本地 Broker，随后订阅客户端会自动连接。")

    def stop_broker(self, *, show_hint=True):
        if self.broker is None and show_hint:
            self.append("本窗口没有启动 Broker。若正在接收数据，请到启动该 Broker 的窗口停止。")
        if self.broker is not None:
            if self.broker.poll() is None:
                # 通知真正的 Broker 正常退出，兼容 Windows venv 的启动器子进程。
                self.stop_file.touch()
                try:
                    self.broker.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    self.append("Broker 仍在退出，请稍后再试。")
                    return False
            self.broker = None
            self.append("本窗口启动的 Broker 已停止。网关应继续采集，恢复后重连。")
        if self.log_file:
            self.log_file.close()
            self.log_file = None
        if self.broker_directory:
            self.broker_directory.cleanup()
            self.broker_directory = None
        return True

    def poll(self):
        if self.broker is not None and self.broker.poll() is not None:
            self.append("Broker 启动失败或退出，请查看临时目录中的 gateway-mqtt-broker.log。")
            self.broker = None
        for _ in range(100):
            try:
                kind, text = self.events.get_nowait()
            except queue.Empty:
                break
            if kind in ("state", "ready"):
                self.mqtt_ready = kind == "ready"
                state = "normal" if self.mqtt_ready else "disabled"
                for button in self.command_buttons:
                    button.configure(state=state)
                if self.mqtt_ready and not self.ota_running:
                    self.ota_start_button.configure(state="normal")
                elif not self.mqtt_ready:
                    self.ota_start_button.configure(state="disabled")
                self.state.set(text)
                self.append(text)
                if self.mqtt_ready and self.auto_sync_time.get():
                    self.sync_time_now()
            elif kind == "reply":
                self.append(f"板子回复 {text}")
            elif kind == "ota_trigger":
                self.send_command(text)
            elif kind == "ota_log":
                self.append(text)
            elif kind == "ota_progress":
                pct, label = text
                if pct is not None:
                    self.ota_progress["value"] = pct
                self.ota_status_text.set(label)
            elif kind == "ota_done":
                ok = bool(text)
                self.ota_running = False
                self.ota_cancel_button.configure(state="disabled")
                self.ota_start_button.configure(state="normal" if self.mqtt_ready else "disabled")
                if not ok and float(self.ota_progress["value"]) < 100.0:
                    self.ota_status_text.set("已中止/失败")
            else:
                self.count += 1
                self.state.set(f"已收到 {self.count} 条 MQTT 数据")
                display_text = text
                match = re.search(r"\butc=(\d+)\s+tv=1\b", text)
                if match:
                    dt_cn = datetime.fromtimestamp(
                        int(match.group(1)), tz=timezone(timedelta(hours=8))
                    )
                    display_text = f"{text}  [{dt_cn:%Y-%m-%d %H:%M:%S}]"
                self.append(display_text)
                sequence, _, _ = text.partition(" ")
                if sequence.startswith("seq=") and sequence[4:].isascii() and sequence[4:].isdecimal():
                    # 显示后再确认。窗口尚未恢复订阅时，板子会保留这条记录。
                    self.client.publish(COMMAND_TOPIC, f"ACK {sequence[4:]}", qos=0)
        self.root.after(100, self.poll)

    def close(self):
        self.ota_cancel_event.set()
        if not self.stop_broker(show_hint=False):
            return
        self.client.disconnect()
        self.client.loop_stop()
        self.root.destroy()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--broker", action="store_true")
    parser.add_argument("--host", default=HOST)
    parser.add_argument("--stop-file")
    args = parser.parse_args()
    logging.basicConfig(level=logging.WARNING)
    if args.broker:
        asyncio.run(run_broker(args.host, args.stop_file))
    else:
        root = tk.Tk()
        MqttWindow(root)
        root.mainloop()


if __name__ == "__main__":
    main()
