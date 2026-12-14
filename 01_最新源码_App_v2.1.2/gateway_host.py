import re
import socket
import time
import tkinter as tk
from tkinter import ttk


HOST = "192.168.10.100"
PORT = 5000
REPLY_TIMEOUT = 5
RELAY_STATES = {"0": "断开", "1": "吸合", "-1": "未确认"}
RELAY_MODES = {"AUTO": "自动", "MANUAL": "手动"}


def temperature_to_x10(text):
    text = text.strip()
    if not re.fullmatch(r"-?[0-9]{1,2}(?:\.[0-9])?", text):
        raise ValueError
    whole, _, fraction = text.lstrip("-").partition(".")
    value = int(whole) * 10 + int(fraction or "0")
    return -value if text.startswith("-") else value


class GatewayHost:
    def __init__(self, root):
        self.root = root
        self.server = None
        self.client = None
        self.received = bytearray()
        self.outgoing = b""
        self.pending = None
        self.deadline = 0

        root.title("工业设备联网网关 · 上位机")
        root.minsize(690, 400)
        root.protocol("WM_DELETE_WINDOW", self.close)
        frame = ttk.Frame(root, padding=14)
        frame.pack(fill="both", expand=True)

        connection = ttk.Frame(frame)
        connection.pack(fill="x")
        self.connection_text = tk.StringVar(value=f"监听地址 {HOST}:{PORT}")
        ttk.Label(connection, textvariable=self.connection_text).pack(side="left")
        self.listen_button = ttk.Button(connection, text="开始监听", command=self.toggle_listening)
        self.listen_button.pack(side="right")

        readings = ttk.LabelFrame(frame, text="设备状态", padding=10)
        readings.pack(fill="x", pady=(10, 0))
        self.sensor = tk.StringVar(value="等待数据")
        self.relay = tk.StringVar(value="—")
        self.mode = tk.StringVar(value="—")
        self.settings = tk.StringVar(value="等待读取")
        for column, (label, variable) in enumerate((
            ("温湿度", self.sensor), ("继电器", self.relay), ("模式", self.mode),
        )):
            readings.columnconfigure(column, weight=1)
            ttk.Label(readings, text=label).grid(row=0, column=column, sticky="w")
            ttk.Label(readings, textvariable=variable).grid(row=1, column=column, sticky="w")
        ttk.Label(readings, textvariable=self.settings).grid(
            row=2, column=0, columnspan=3, sticky="w", pady=(8, 0))

        parameters = ttk.LabelFrame(frame, text="修改参数", padding=10)
        parameters.pack(fill="x", pady=(10, 0))
        self.period = tk.StringVar()
        self.on_temp = tk.StringVar()
        self.off_temp = tk.StringVar()
        self.controls = []
        for row, column, label, variable in (
            (0, 0, "采集间隔 (ms)", self.period),
            (1, 0, "吸合温度 (°C)", self.on_temp),
            (1, 2, "断开温度 (°C)", self.off_temp),
        ):
            ttk.Label(parameters, text=label).grid(row=row, column=column, sticky="w", padx=4)
            entry = ttk.Entry(parameters, textvariable=variable, width=9)
            entry.grid(row=row, column=column + 1, padx=4, pady=3)
            self.controls.append(entry)
        for row, callback in ((0, self.apply_period), (1, self.apply_thresholds)):
            button = ttk.Button(parameters, text="应用", command=callback)
            button.grid(row=row, column=4, padx=8)
            self.controls.append(button)

        actions = ttk.Frame(frame)
        actions.pack(fill="x", pady=10)
        for label, command in (("刷新状态", "STATUS"), ("吸合", "RELAY ON"),
                               ("断开", "RELAY OFF"), ("恢复自动", "RELAY AUTO")):
            button = ttk.Button(actions, text=label, command=lambda cmd=command: self.send(cmd))
            button.pack(side="left", padx=(0, 5))
            self.controls.append(button)
        self.log = tk.Text(frame, height=7, wrap="word", state="disabled")
        self.log.pack(fill="both", expand=True)
        self.update_controls()
        root.after(40, self.poll)

    def report(self, message):
        self.log.configure(state="normal")
        self.log.insert("end", f"{time.strftime('%H:%M:%S')}  {message}\n")
        self.log.delete("1.0", "end - 150 lines linestart")
        self.log.see("end")
        self.log.configure(state="disabled")

    def update_controls(self):
        state = "normal" if self.client is not None and self.pending is None else "disabled"
        for widget in self.controls:
            widget.configure(state=state)

    def toggle_listening(self):
        if self.server is not None:
            self.stop()
            return
        server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        try:
            server.bind((HOST, PORT))
            server.listen(1)
            server.setblocking(False)
        except OSError as error:
            server.close()
            hint = {
                10048: "端口已被占用，请先停止网络助手的监听",
                10049: "本机地址不可用，请检查有线网卡的 IPv4 地址和地址冲突",
            }.get(getattr(error, "winerror", None), str(error))
            self.report(f"监听失败 · {hint}")
            return
        self.server = server
        self.listen_button.configure(text="停止监听")
        self.connection_text.set(f"{HOST}:{PORT} 等待网关连接")

    def disconnect(self, reason):
        if self.client is not None:
            self.client.close()
            self.client = None
            if self.pending is not None:
                self.report(f"{self.pending} 的结果未确认")
            self.report(reason)
        self.pending = None
        self.received.clear()
        self.outgoing = b""
        self.sensor.set("等待数据")
        self.relay.set("—")
        self.mode.set("—")
        self.settings.set("等待读取")
        self.connection_text.set(f"{HOST}:{PORT} 等待网关连接")
        self.update_controls()

    def stop(self):
        self.disconnect("已停止监听")
        if self.server is not None:
            self.server.close()
            self.server = None
        self.connection_text.set(f"监听地址 {HOST}:{PORT}")
        self.listen_button.configure(text="开始监听")

    def close(self):
        self.stop()
        self.root.destroy()

    def send(self, command):
        if self.client is None or self.pending is not None:
            return
        self.pending = command
        self.outgoing = (command + "\r\n").encode("ascii")
        self.deadline = time.monotonic() + REPLY_TIMEOUT
        self.report(f"发送 {command}")
        self.update_controls()

    def apply_period(self):
        value = self.period.get().strip()
        if not re.fullmatch(r"[0-9]{4,5}", value) or not 1000 <= int(value) <= 10000:
            self.report("请输入 1000～10000 ms 的整数")
            return
        self.send(f"PERIOD {int(value)}")

    def apply_thresholds(self):
        try:
            on = temperature_to_x10(self.on_temp.get())
            off = temperature_to_x10(self.off_temp.get())
        except ValueError:
            self.report("请输入温度，最多保留一位小数")
            return
        if not -400 <= off < on <= 800:
            self.report("温度范围为 -40.0～80.0°C，吸合温度须高于断开温度")
            return
        self.send(f"THRESH {on} {off}")

    def handle_line(self, line):
        words = line.split()
        if not words:
            return
        fields = dict(word.split("=", 1) for word in words if "=" in word)
        kind = words[0]
        if kind == "STATUS" or kind.startswith("seq="):
            try:
                temperature = int(fields["temp_x10"]) / 10
                humidity = int(fields["hum_x10"]) / 10
                self.sensor.set(f"{temperature:.1f} °C / {humidity:.1f} %RH")
            except (ValueError, KeyError):
                self.sensor.set("等待数据" if fields.get("sensor") == "NOT_READY" else "采集失败")
            if "relay" in fields:
                self.relay.set(RELAY_STATES.get(fields["relay"], "未确认"))
            if kind != "STATUS":
                return
            self.mode.set(RELAY_MODES.get(fields.get("mode"), "—"))
            try:
                self.period.set(str(int(fields["period_ms"])))
                self.on_temp.set(f"{int(fields['on_x10']) / 10:.1f}")
                self.off_temp.set(f"{int(fields['off_x10']) / 10:.1f}")
                self.settings.set(f"当前间隔 {self.period.get()} ms  ·  "
                                  f"吸合 {self.on_temp.get()} °C  ·  断开 {self.off_temp.get()} °C")
            except (ValueError, KeyError):
                self.settings.set("网关回复缺少完整参数")

        self.report(f"收到 {line}")
        if self.pending is None:
            return
        expected = self.pending.split()[0]
        if kind != expected or (kind == "RELAY" and not line.startswith(self.pending + " ")):
            return
        self.pending = None
        self.update_controls()
        # 修改之后向网关重新读参数，以网关实际状态为准。
        if kind == "RELAY" or (kind in {"PERIOD", "THRESH"} and fields.get("result") == "OK"):
            self.send("STATUS")

    def poll(self):
        if self.server is not None and self.client is None:
            try:
                client, address = self.server.accept()
            except BlockingIOError:
                pass
            except OSError as error:
                self.report(f"监听出错 {error}")
                self.stop()
            else:
                client.setblocking(False)
                self.client = client
                self.connection_text.set(f"已连接网关 {address[0]}:{address[1]}")
                self.send("STATUS")
        if self.client is not None:
            self.poll_client()
        self.root.after(40, self.poll)

    def poll_client(self):
        try:
            if self.outgoing:
                try:
                    sent = self.client.send(self.outgoing)
                    self.outgoing = self.outgoing[sent:]
                except BlockingIOError:
                    pass
            try:
                chunk = self.client.recv(4096)
            except BlockingIOError:
                chunk = None
            if chunk == b"":
                self.disconnect("网关已断开")
                return
            if chunk:
                self.received.extend(chunk)
                while (end := self.received.find(b"\n")) >= 0:
                    if end > 512:
                        self.disconnect("网关数据行过长")
                        return
                    line = self.received[:end].decode("ascii", errors="replace").rstrip("\r")
                    del self.received[:end + 1]
                    self.handle_line(line)
                if len(self.received) > 512:
                    self.disconnect("网关数据行过长")
                    return
        except OSError as error:
            self.disconnect(f"网关连接中断 {error}")
            return
        if self.pending is not None and time.monotonic() >= self.deadline:
            self.disconnect("等待回复超时，等待网关重新连接")


if __name__ == "__main__":
    window = tk.Tk()
    GatewayHost(window)
    window.mainloop()
