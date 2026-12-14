"""Gateway_FromZero v2.1.1 (OLED I2C1 9-SCL 总线自愈) 远程 OTA 真机验收脚本。"""

from collections import deque
from datetime import datetime
from pathlib import Path
import queue
import re
import socket
import subprocess
import sys
import threading
import time
import zlib

import paho.mqtt.client as mqtt

PROJECT_DIR = Path(__file__).resolve().parents[2] / "01_最新源码_App_v2.1.2"
TOOLS_DIR = PROJECT_DIR / "tools"
BIN_PATH = PROJECT_DIR / "Debug" / "Gateway_FromZero.bin"
LOG_PATH = Path(__file__).resolve().parent.parent / "TF卡与v2.1.2验收" / "v2_1_1_OTA与I2C自愈验收日志.txt"

HOST = "192.168.10.100"
MQTT_PORT = 1883
OTA_PORT = 6000
TARGET_VERSION = "2.1.1"
CMD_TOPIC = "gw/01/cmd"
STATUS_TOPIC = "gw/01/status"
TELEMETRY_TOPIC = "gw/01/telemetry"

sys.path.insert(0, str(TOOLS_DIR))
import ota_server  # noqa: E402


class Logger:
    def __init__(self, path: Path):
        self.path = path
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self._lock = threading.RLock()
        self._stdout = sys.stdout
        self._fp = self.path.open("w", encoding="utf-8")

    def log(self, msg: str):
        ts = datetime.now().strftime("%H:%M:%S")
        line = f"[{ts}] {msg}"
        with self._lock:
            self._stdout.write(line + "\n")
            self._stdout.flush()
            self._fp.write(line + "\n")
            self._fp.flush()

    def close(self):
        with self._lock:
            self._fp.close()


def is_port_open(host: str, port: int, timeout: float = 0.8) -> bool:
    try:
        with socket.create_connection((host, port), timeout=timeout):
            return True
    except OSError:
        return False


def start_broker_if_needed(logger: Logger):
    if is_port_open(HOST, MQTT_PORT):
        logger.log(f"检测到 {HOST}:{MQTT_PORT} 已有 MQTT Broker 在运行，直接复用（退出时不关闭）。")
        return None

    logger.log(f"{HOST}:{MQTT_PORT} 未检测到 Broker，正在临时启动 gateway_mqtt.py --broker ...")
    proc = subprocess.Popen(
        [sys.executable, str(PROJECT_DIR / "gateway_mqtt.py"), "--broker"],
        cwd=str(PROJECT_DIR),
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    deadline = time.monotonic() + 10.0
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            out = proc.stdout.read().decode("utf-8", errors="replace") if proc.stdout else ""
            raise RuntimeError(f"临时 Broker 启动失败退出，输出: {out}")
        if is_port_open(HOST, MQTT_PORT, timeout=0.5):
            logger.log(f"临时 Broker 已就绪 (PID={proc.pid})。")
            return proc
        time.sleep(0.3)

    proc.terminate()
    raise TimeoutError("等待临时 Broker 监听 1883 端口超时 (10s)。")


class MqttMonitor:
    def __init__(self, logger: Logger):
        self.logger = logger
        self.status_queue: queue.Queue[tuple[float, str]] = queue.Queue()
        self.telemetry_queue: queue.Queue[tuple[float, str]] = queue.Queue()
        self.connected_event = threading.Event()
        self.client = mqtt.Client(
            mqtt.CallbackAPIVersion.VERSION2,
            client_id=f"verify-v211-{time.time_ns()}",
        )
        self.client.on_connect = self._on_connect
        self.client.on_message = self._on_message

    def _on_connect(self, client, _u, _f, reason, _p):
        if reason.is_failure:
            self.logger.log(f"[MQTT] 连接失败: {reason}")
            return
        client.subscribe([(STATUS_TOPIC, 0), (TELEMETRY_TOPIC, 0)])
        self.connected_event.set()
        self.logger.log(f"[MQTT] 已连接 {HOST}:{MQTT_PORT} 并订阅 {STATUS_TOPIC}, {TELEMETRY_TOPIC}")

    def _on_message(self, _client, _u, msg):
        now = time.monotonic()
        text = msg.payload.decode("utf-8", errors="replace").strip()
        if msg.topic == STATUS_TOPIC:
            self.logger.log(f"[STATUS] {text}")
            self.status_queue.put((now, text))
        elif msg.topic == TELEMETRY_TOPIC:
            self.logger.log(f"[TELEM]  {text}")
            self.telemetry_queue.put((now, text))

    def start(self):
        self.client.connect(HOST, MQTT_PORT, keepalive=30)
        self.client.loop_start()
        if not self.connected_event.wait(timeout=10.0):
            raise TimeoutError("MQTT 客户端连接超时 (10s)")

    def stop(self):
        try:
            self.client.disconnect()
        finally:
            self.client.loop_stop()

    def send_cmd(self, cmd: str):
        self.logger.log(f"[CMD ->] {cmd}")
        self.client.publish(CMD_TOPIC, cmd, qos=0)

    def drain_queues(self):
        while not self.status_queue.empty():
            self.status_queue.get_nowait()
        while not self.telemetry_queue.empty():
            self.telemetry_queue.get_nowait()

    def wait_for_status(self, prefix: str, timeout: float = 6.0) -> str | None:
        deadline = time.monotonic() + timeout
        buffered = deque()
        found = None
        while time.monotonic() < deadline:
            try:
                ts, text = self.status_queue.get(timeout=0.3)
            except queue.Empty:
                continue
            if text.startswith(prefix):
                found = text
                break
            buffered.append((ts, text))
        while buffered:
            self.status_queue.put(buffered.popleft())
        return found


class ProgressFilterStdout:
    """拦截 ota_server.handle_client 的 \\r 进度输出，转成按 10% 步进的日志。"""

    def __init__(self, logger: Logger, orig_stdout):
        self.logger = logger
        self.orig = orig_stdout
        self._buf = ""
        self._last_pct_bucket = -1

    def write(self, s: str):
        self._buf += s
        while "\n" in self._buf:
            line, self._buf = self._buf.split("\n", 1)
            clean = line.strip("\r").strip()
            if clean:
                self.logger.log(clean)
        if "\r" in self._buf:
            parts = self._buf.split("\r")
            self._buf = parts[-1]
            for seg in parts[:-1]:
                self._check_progress(seg.strip())
            self._check_progress(self._buf.strip())
        return len(s)

    def _check_progress(self, seg: str):
        m = re.search(r"推送进度:\s*(\d+/\d+\s*B)\s*\(\s*([\d.]+)%\)", seg)
        if m:
            pct = float(m.group(2))
            bucket = int(pct // 10)
            if bucket > self._last_pct_bucket or pct >= 99.9:
                self._last_pct_bucket = bucket
                self.logger.log(f"[OTA-SRV] 推送进度: {m.group(1)} ({pct:5.1f}%)")

    def flush(self):
        self.orig.flush()


def push_ota(logger: Logger, monitor: MqttMonitor, image_data: bytes, ver_int: int) -> float:
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((HOST, OTA_PORT))
    srv.listen(1)
    srv.settimeout(1.0)
    logger.log(f"[OTA-SRV] 正在监听 {HOST}:{OTA_PORT}，总超时 180s ...")

    t_start = time.monotonic()
    reconnects = 0
    deadline = t_start + 180.0
    monitor.send_cmd(f"OTA {OTA_PORT}")

    orig_stdout = sys.stdout
    try:
        while time.monotonic() < deadline:
            try:
                conn, addr = srv.accept()
            except socket.timeout:
                continue
            sys.stdout = ProgressFilterStdout(logger, orig_stdout)
            try:
                with conn:
                    status = ota_server.handle_client(conn, addr, image_data, ver_int)
            finally:
                sys.stdout = orig_stdout
            if status == "done":
                elapsed = time.monotonic() - t_start
                time.sleep(1.2)
                return elapsed
            if status == "fail":
                raise RuntimeError("板子返回 FAIL，中止 OTA")
            reconnects += 1
            if reconnects > 5:
                raise RuntimeError("OTA 重连次数超过上限 (5)")
        raise TimeoutError("OTA 推送总超时 (180s)")
    finally:
        sys.stdout = orig_stdout
        srv.close()


def extract_field(line: str | None, key: str) -> str | None:
    if not line:
        return None
    m = re.search(rf"\b{key}=([^\s]+)", line)
    return m.group(1) if m else None


def main() -> int:
    logger = Logger(LOG_PATH)
    broker_proc = None
    monitor = None
    exit_code = 0

    try:
        logger.log("=== v2.1.1 (OLED I2C1 9-SCL 总线自愈) 远程 OTA 真机验收开始 ===")
        image_data = BIN_PATH.read_bytes()
        sp, reset = ota_server.validate_app_bin(image_data)
        crc32 = zlib.crc32(image_data) & 0xFFFFFFFF
        ver_int = ota_server.parse_version(TARGET_VERSION)
        logger.log(
            f"镜像校验通过: {BIN_PATH.name}, size={len(image_data)} B, "
            f"SP=0x{sp:08X}, Reset=0x{reset:08X}, CRC32=0x{crc32:08X}"
        )

        broker_proc = start_broker_if_needed(logger)
        monitor = MqttMonitor(logger)
        monitor.start()

        # 阶段 1: 基线确认
        logger.log("--- [阶段 1] 升级前基线确认 ---")
        baseline_ver = None
        for _ in range(3):
            monitor.send_cmd("VERSION")
            baseline_ver = monitor.wait_for_status("VERSION ", timeout=5.0)
            if baseline_ver:
                break
        if not baseline_ver:
            raise RuntimeError("未收到板子当前 VERSION 回复")
        logger.log(f"基线版本: {baseline_ver}")

        # 阶段 2: OTA 推送 v2.1.1
        logger.log("--- [阶段 2] 远程 OTA 推送 v2.1.1 ---")
        ota_elapsed = push_ota(logger, monitor, image_data, ver_int)
        logger.log(f"OTA 传输完成，耗时 {ota_elapsed:.2f}s，进入 Bootloader 搬运与 15s 转正等待期...")

        # 阶段 3: 等待 v2.1.1 上线转正
        logger.log("--- [阶段 3] 等待新固件上线并转正 (fw=2.1.1, ota=CONFIRMED) ---")
        monitor.drain_queues()
        wait_deadline = time.monotonic() + 160.0
        confirmed_ver = None
        old_ver_first_seen = None
        last_poll = 0.0

        while time.monotonic() < wait_deadline:
            now = time.monotonic()
            if now - last_poll >= 4.0:
                monitor.send_cmd("VERSION")
                last_poll = now
            try:
                _, st = monitor.status_queue.get(timeout=0.5)
            except queue.Empty:
                continue
            if st.startswith("VERSION "):
                if "fw=2.1.1" in st and "ota=CONFIRMED" in st:
                    confirmed_ver = st
                    break
                if "fw=2.1.0" in st:
                    if old_ver_first_seen is None:
                        old_ver_first_seen = time.monotonic()
                    elif time.monotonic() - old_ver_first_seen >= 20.0:
                        raise RuntimeError(f"检测到板子持续停留在旧版本，疑似回滚: {st}")
                else:
                    old_ver_first_seen = None

        if not confirmed_ver:
            raise TimeoutError("160s 内未收到 fw=2.1.1 且 ota=CONFIRMED")
        logger.log(f"新固件已转正上线: {confirmed_ver}")

        # 阶段 4: 观察 20s 业务与 SD/RTC 状态
        logger.log("--- [阶段 4] 复查 TIME / STATUS / SD 并持续观测 20 秒 ---")
        monitor.drain_queues()
        monitor.send_cmd("TIME")
        time_init = monitor.wait_for_status("TIME ", timeout=6.0)
        monitor.send_cmd("STATUS")
        status_init = monitor.wait_for_status("STATUS ", timeout=6.0)
        monitor.send_cmd("SD")
        sd_init = monitor.wait_for_status("SD ", timeout=6.0)

        telem_list = []
        obs_start = time.monotonic()
        while time.monotonic() - obs_start < 20.0:
            try:
                telem_list.append(monitor.telemetry_queue.get(timeout=0.5))
            except queue.Empty:
                pass

        monitor.send_cmd("SD")
        sd_final = monitor.wait_for_status("SD ", timeout=6.0)
        monitor.send_cmd("STATUS")
        status_final = monitor.wait_for_status("STATUS ", timeout=6.0)
        monitor.send_cmd("TIME")
        time_final = monitor.wait_for_status("TIME ", timeout=6.0)

        while not monitor.telemetry_queue.empty():
            telem_list.append(monitor.telemetry_queue.get_nowait())

        logger.log("=== [阶段 5] v2.1.1 验收汇总 ===")
        logger.log(f"OTA 耗时        : {ota_elapsed:.2f} s")
        logger.log(f"版本转正        : {confirmed_ver}")
        logger.log(f"初始 SD         : {sd_init}")
        logger.log(f"结束 SD         : {sd_final}")
        logger.log(f"结束 STATUS     : {status_final}")
        logger.log(f"结束 TIME       : {time_final}")
        logger.log(f"20s 遥测条数    : {len(telem_list)}")

        sd_ok = extract_field(sd_final, "state") == "OK" and extract_field(sd_final, "clk") == "1"
        no_err = (
            extract_field(sd_final, "trunc") == "0"
            and extract_field(sd_final, "ioerr") == "0"
            and extract_field(sd_final, "gap") == "0"
        )
        iwdg_ok = extract_field(time_final, "iwdg") == "0"
        telem_ok = len(telem_list) >= 8

        arch1 = int(extract_field(sd_init, "arch_id") or 0)
        arch2 = int(extract_field(sd_final, "arch_id") or 0)
        arch_grow = arch2 > arch1

        for name, ok in (
            ("fw=2.1.1 & CONFIRMED", True),
            ("SD state=OK & clk=1", sd_ok),
            ("SD trunc=0 & ioerr=0 & gap=0", no_err),
            ("arch_id 持续增长", arch_grow),
            ("TIME iwdg=0", iwdg_ok),
            ("20s 遥测 >= 8 条", telem_ok),
        ):
            logger.log(f"检查项 [{name}]: {'PASS' if ok else 'FAIL'}")
            if not ok:
                exit_code = 2

        logger.log(f"最终 conclusions: arch_id={arch1}->{arch2}, exit_code={exit_code}")
    except Exception as exc:
        logger.log(f"[ERROR] 验收异常: {exc}")
        exit_code = 1
    finally:
        if monitor is not None:
            monitor.stop()
        if broker_proc is not None and broker_proc.poll() is None:
            broker_proc.terminate()
            try:
                broker_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                broker_proc.kill()
        logger.close()

    return exit_code


if __name__ == "__main__":
    sys.exit(main())
