"""Gateway_FromZero v2.1.0 (V2.0 模块 B: TF 卡归档) 远程 OTA 与首轮真机验收脚本。"""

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
LOG_PATH = Path(__file__).resolve().parent.parent / "TF卡与v2.1.2验收" / "v2_1_0_OTA与SD首轮真机验收日志.txt"

HOST = "192.168.10.100"
MQTT_PORT = 1883
OTA_PORT = 6000
TARGET_VERSION = "2.1.0"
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
            client_id=f"verify-v210-{time.time_ns()}",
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
    """拦截 ota_server.handle_client 的 \\r 进度输出，转成按 10% 步进的干净日志。"""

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


def push_ota_v210(logger: Logger, monitor: MqttMonitor, image_data: bytes, ver_int: int) -> float:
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


def main() -> int:
    logger = Logger(LOG_PATH)
    broker_proc = None
    monitor = None
    exit_code = 0

    try:
        logger.log("=== V2.0 模块 B (v2.1.0) 远程 OTA 与 SD 首轮真机验收开始 ===")
        if not BIN_PATH.exists():
            raise FileNotFoundError(f"找不到固件镜像: {BIN_PATH}")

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

        # Step 1: 升级前基线确认
        logger.log("--- [阶段 1] 升级前基线确认 (最多等待 20s) ---")
        telem_received = False
        baseline_ver = None
        monitor.send_cmd("VERSION")
        t0 = time.monotonic()
        while time.monotonic() - t0 < 20.0:
            if not telem_received:
                try:
                    monitor.telemetry_queue.get(timeout=0.3)
                    telem_received = True
                except queue.Empty:
                    pass
            if baseline_ver is None:
                try:
                    _, st = monitor.status_queue.get_nowait()
                    if st.startswith("VERSION "):
                        baseline_ver = st
                except queue.Empty:
                    pass
            if telem_received and baseline_ver is not None:
                break
            if baseline_ver is None and time.monotonic() - t0 > 5.0:
                monitor.send_cmd("VERSION")
                time.sleep(2.0)

        if baseline_ver is None:
            raise RuntimeError("20s 内未收到板子升级前 VERSION 回复，请确认板子已上电并联网。")
        logger.log(f"基线确认完成: telem={telem_received}, {baseline_ver}")

        # Step 2: 远程 OTA 推送 v2.1.0
        logger.log("--- [阶段 2] 远程 OTA 推送 v2.1.0 ---")
        ota_elapsed = push_ota_v210(logger, monitor, image_data, ver_int)
        logger.log(f"OTA 传输完成，耗时 {ota_elapsed:.2f}s，进入 Bootloader 搬运与 15s 转正等待期...")

        # Step 3: 等待 Bootloader 搬运 + 启动 + 15s 转正 (最多 160s)
        logger.log("--- [阶段 3] 等待新固件上线并转正 (fw=2.1.0, ota=CONFIRMED) ---")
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
                if "fw=2.1.0" in st and "ota=CONFIRMED" in st:
                    confirmed_ver = st
                    break
                if "fw=2.0.2" in st:
                    if old_ver_first_seen is None:
                        old_ver_first_seen = time.monotonic()
                    elif time.monotonic() - old_ver_first_seen >= 20.0:
                        raise RuntimeError(f"检测到板子持续停留在旧版本，疑似发生 OTA 回滚: {st}")
                else:
                    old_ver_first_seen = None

        if confirmed_ver is None:
            raise TimeoutError("160s 内未收到 fw=2.1.0 且 ota=CONFIRMED")
        logger.log(f"新固件已转正上线: {confirmed_ver}")

        # Step 4: 初始 TIME / STATUS / SD 检查 + 65 秒归档观测
        logger.log("--- [阶段 4] RTC、STATUS 与 SD 65 秒持续归档观测 ---")
        monitor.drain_queues()

        monitor.send_cmd("TIME")
        time_init = monitor.wait_for_status("TIME ", timeout=6.0)
        if time_init is None:
            raise RuntimeError("未收到 TIME 回复")
        if "valid=0" in time_init:
            unix_now = int(time.time())
            logger.log(f"检测到 valid=0，自动下发 TIME {unix_now} 校时...")
            monitor.send_cmd(f"TIME {unix_now}")
            monitor.wait_for_status("TIME ", timeout=6.0)
            time.sleep(2.0)
            monitor.send_cmd("TIME")
            time_init = monitor.wait_for_status("TIME ", timeout=6.0)

        monitor.send_cmd("STATUS")
        status_init = monitor.wait_for_status("STATUS ", timeout=6.0)
        monitor.send_cmd("SD")
        sd_init = monitor.wait_for_status("SD ", timeout=6.0)

        sd_samples = []
        if sd_init:
            sd_samples.append((time.monotonic(), sd_init))

        telem_records = []
        obs_start = time.monotonic()
        obs_duration = 65.0
        next_sd_poll = obs_start + 10.0

        while time.monotonic() - obs_start < obs_duration:
            now = time.monotonic()
            if now >= next_sd_poll:
                monitor.send_cmd("SD")
                next_sd_poll += 10.0
            try:
                ts, txt = monitor.telemetry_queue.get(timeout=0.3)
                telem_records.append((ts, txt))
            except queue.Empty:
                pass
            while not monitor.status_queue.empty():
                ts, st = monitor.status_queue.get_nowait()
                if st.startswith("SD "):
                    sd_samples.append((ts, st))

        # 结束前再查一次 SD / STATUS / TIME
        monitor.send_cmd("SD")
        sd_final = monitor.wait_for_status("SD ", timeout=6.0)
        if sd_final:
            sd_samples.append((time.monotonic(), sd_final))
        else:
            sd_final = sd_samples[-1][1] if sd_samples else ""

        monitor.send_cmd("STATUS")
        status_final = monitor.wait_for_status("STATUS ", timeout=6.0)
        monitor.send_cmd("TIME")
        time_final = monitor.wait_for_status("TIME ", timeout=6.0)

        # 顺手收完残留遥测
        while not monitor.telemetry_queue.empty():
            telem_records.append(monitor.telemetry_queue.get_nowait())

        # Step 5: 汇总判定
        logger.log("=== [阶段 5] 关键验收指标汇总 ===")
        logger.log(f"OTA 推送耗时        : {ota_elapsed:.2f} s")
        logger.log(f"固件转正状态        : {confirmed_ver}")
        logger.log(f"初始 TIME           : {time_init}")
        logger.log(f"结束 TIME           : {time_final}")
        logger.log(f"初始 STATUS         : {status_init}")
        logger.log(f"结束 STATUS         : {status_final}")
        logger.log(f"初始 SD             : {sd_samples[0][1] if sd_samples else 'N/A'}")
        logger.log(f"结束 SD             : {sd_final}")
        logger.log(f"SD 采样次数         : {len(sd_samples)}")

        if len(telem_records) >= 2:
            intervals = [
                telem_records[i][0] - telem_records[i - 1][0]
                for i in range(1, len(telem_records))
            ]
            avg_int = sum(intervals) / len(intervals)
            max_int = max(intervals)
            min_int = min(intervals)
            logger.log(
                f"遥测统计            : {len(telem_records)} 条, 平均间隔 {avg_int:.2f} s "
                f"(min={min_int:.2f}s, max={max_int:.2f}s)"
            )
        else:
            logger.log(f"遥测统计            : {len(telem_records)} 条")

        # 解析最终 SD 与 TIME 字段做自动校验
        def extract_field(line: str | None, key: str) -> str | None:
            if not line:
                return None
            m = re.search(rf"\b{key}=([^\s]+)", line)
            return m.group(1) if m else None

        sd_state = extract_field(sd_final, "state")
        sd_clk = extract_field(sd_final, "clk")
        sd_arch_first = extract_field(sd_samples[0][1] if sd_samples else "", "arch_id")
        sd_arch_last = extract_field(sd_final, "arch_id")
        sd_pend = extract_field(sd_final, "pend")
        sd_gap = extract_field(sd_final, "gap")
        sd_trunc = extract_field(sd_final, "trunc")
        sd_ioerr = extract_field(sd_final, "ioerr")
        sd_free_mb = extract_field(sd_final, "free_mb")
        iwdg_final = extract_field(time_final, "iwdg")
        lse_final = extract_field(time_final, "lse")
        valid_final = extract_field(time_final, "valid")

        checks = [
            ("fw=2.1.0 & CONFIRMED", "fw=2.1.0" in confirmed_ver and "ota=CONFIRMED" in confirmed_ver),
            ("TIME lse=1", lse_final == "1"),
            ("TIME valid=1", valid_final == "1"),
            ("TIME iwdg=0", iwdg_final == "0"),
            ("SD clk=1", sd_clk == "1"),
            ("SD state=OK", sd_state == "OK"),
            ("SD arch_id > 0", sd_arch_last is not None and int(sd_arch_last) > 0),
            ("SD trunc=0", sd_trunc == "0"),
            ("SD ioerr=0", sd_ioerr == "0"),
            ("SD gap=0", sd_gap == "0"),
            ("遥测条数 >= 25", len(telem_records) >= 25),
        ]
        all_ok = True
        for name, ok in checks:
            logger.log(f"检查项 [{name}]: {'PASS' if ok else 'FAIL'}")
            if not ok:
                all_ok = False

        logger.log(
            f"arch_id 变化: {sd_arch_first} -> {sd_arch_last}, "
            f"pend={sd_pend}, free_mb={sd_free_mb}, iwdg={iwdg_final}"
        )
        if not all_ok:
            exit_code = 2
            logger.log("最终结论: 部分验收项未达标，请检查上方日志！")
        else:
            logger.log("最终结论: V2.0 模块 B 首轮 OTA 与 TF 卡归档真机验收全部通过！")
    except Exception as exc:
        logger.log(f"[ERROR] 验收流程异常中断: {exc}")
        exit_code = 1
    finally:
        if monitor is not None:
            monitor.stop()
        if broker_proc is not None and broker_proc.poll() is None:
            logger.log(f"正在关闭临时启动的 Broker (PID={broker_proc.pid}) ...")
            broker_proc.terminate()
            try:
                broker_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                broker_proc.kill()
            logger.log("临时 Broker 已关闭，1883 端口已释放。")
        logger.close()

    return exit_code


if __name__ == "__main__":
    sys.exit(main())
