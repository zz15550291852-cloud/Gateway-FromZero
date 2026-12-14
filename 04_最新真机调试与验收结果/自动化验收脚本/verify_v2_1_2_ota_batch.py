"""Gateway_FromZero v2.1.2 远程 OTA + RTC 校验 + 16 条批写与稳态严格零 FAIL 验收脚本。"""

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
LOG_PATH = Path(__file__).resolve().parent.parent / "TF卡与v2.1.2验收" / "v2_1_2_OTA与16条批写严格验收日志.txt"

HOST = "192.168.10.100"
MQTT_PORT = 1883
OTA_PORT = 6000
TARGET_VERSION = "2.1.2"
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
        return None, False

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
            return proc, True
        time.sleep(0.3)

    proc.terminate()
    raise TimeoutError("等待临时 Broker 监听 1883 端口超时 (10s)。")


class MqttMonitor:
    def __init__(self, logger: Logger, send_ack: bool):
        self.logger = logger
        self.send_ack = send_ack
        self.status_queue: queue.Queue[tuple[float, str]] = queue.Queue()
        self.telemetry_queue: queue.Queue[tuple[float, str]] = queue.Queue()
        self.connected_event = threading.Event()
        self.log_telemetry = True
        self.ack_count = 0
        self.client = mqtt.Client(
            mqtt.CallbackAPIVersion.VERSION2,
            client_id=f"verify-v212-{time.time_ns()}",
        )
        self.client.on_connect = self._on_connect
        self.client.on_message = self._on_message

    def _on_connect(self, client, _u, _f, reason, _p):
        if reason.is_failure:
            self.logger.log(f"[MQTT] 连接失败: {reason}")
            return
        client.subscribe([(TELEMETRY_TOPIC, 1), (STATUS_TOPIC, 0)])
        self.connected_event.set()
        self.logger.log(f"[MQTT] 已连接 {HOST}:{MQTT_PORT} 并订阅 {TELEMETRY_TOPIC}(QoS1), {STATUS_TOPIC}(QoS0)")

    def _on_message(self, _client, _u, msg):
        now = time.monotonic()
        text = msg.payload.decode("utf-8", errors="replace").strip()
        if msg.topic == STATUS_TOPIC:
            self.logger.log(f"[STATUS] {text}")
            self.status_queue.put((now, text))
        elif msg.topic == TELEMETRY_TOPIC:
            if self.log_telemetry:
                self.logger.log(f"[TELEM]  {text}")
            self.telemetry_queue.put((now, text))
            if self.send_ack:
                seq, _, _ = text.partition(" ")
                if seq.startswith("seq=") and seq[4:].isascii() and seq[4:].isdecimal():
                    self.client.publish(CMD_TOPIC, f"ACK {seq[4:]}", qos=0)
                    self.ack_count += 1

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
        logger.log("=== v2.1.2 远程 OTA + RTC 校验 + 16 条批写严格零 FAIL 验收开始 ===")
        image_data = BIN_PATH.read_bytes()
        sp, reset = ota_server.validate_app_bin(image_data)
        crc32 = zlib.crc32(image_data) & 0xFFFFFFFF
        ver_int = ota_server.parse_version(TARGET_VERSION)
        logger.log(
            f"镜像校验通过: {BIN_PATH.name}, size={len(image_data)} B, "
            f"SP=0x{sp:08X}, Reset=0x{reset:08X}, CRC32=0x{crc32:08X}"
        )

        broker_proc, started_broker = start_broker_if_needed(logger)
        monitor = MqttMonitor(logger, send_ack=started_broker)
        monitor.start()

        # 阶段 1: 升级前基线确认
        logger.log("--- [阶段 1] 升级前基线确认 ---")
        baseline_ver = None
        for _ in range(4):
            monitor.send_cmd("VERSION")
            baseline_ver = monitor.wait_for_status("VERSION ", timeout=5.0)
            if baseline_ver:
                break
        if not baseline_ver:
            raise RuntimeError("未收到升级前 VERSION 回复")
        logger.log(f"基线版本: {baseline_ver}")

        # 阶段 2: 远程 OTA 推送 v2.1.2
        logger.log("--- [阶段 2] 远程 OTA 推送 v2.1.2 ---")
        ota_elapsed = push_ota(logger, monitor, image_data, ver_int)
        logger.log(f"OTA 传输完成，耗时 {ota_elapsed:.2f}s，进入 Bootloader 搬运与 15s 转正等待期...")

        # 阶段 3: 等待 v2.1.2 上线并转正
        logger.log("--- [阶段 3] 等待新固件上线并转正 (fw=2.1.2, ota=CONFIRMED) ---")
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
                if "fw=2.1.2" in st and "ota=CONFIRMED" in st:
                    confirmed_ver = st
                    break
                if "fw=2.1.1" in st:
                    if old_ver_first_seen is None:
                        old_ver_first_seen = time.monotonic()
                    elif time.monotonic() - old_ver_first_seen >= 20.0:
                        raise RuntimeError(f"板子疑似回滚回旧版本: {st}")
                else:
                    old_ver_first_seen = None
        if not confirmed_ver:
            raise TimeoutError("160s 内未收到 fw=2.1.2 且 ota=CONFIRMED")
        logger.log(f"新固件已转正上线: {confirmed_ver}")

        # 阶段 4: RTC 校时与异常范围防护验证
        logger.log("--- [阶段 4] RTC 非法时间拦截 + 合法校时与互斥锁无阻塞验证 ---")
        monitor.drain_queues()
        monitor.send_cmd("TIME 1000")
        time_invalid_reply = monitor.wait_for_status("TIME ", timeout=6.0)
        sync_ts = int(time.time())
        monitor.send_cmd(f"TIME {sync_ts}")
        time_ok_reply = monitor.wait_for_status("TIME ", timeout=6.0)
        time.sleep(1.5)
        monitor.send_cmd("TIME")
        time_after = monitor.wait_for_status("TIME ", timeout=6.0)

        # 阶段 5: 等待排空积压进入真正稳态 (连续 2 条 replay=0 且 age_ms < 1500)
        logger.log("--- [阶段 5] 排空重放/积压，等待进入稳态 (连续 2 条 age_ms < 1500) ---")
        steady_deadline = time.monotonic() + 60.0
        consecutive_live = 0
        while time.monotonic() < steady_deadline:
            try:
                _, txt = monitor.telemetry_queue.get(timeout=0.5)
            except queue.Empty:
                continue
            replay_v = extract_field(txt, "replay")
            age_s = extract_field(txt, "age_ms")
            age_v = int(age_s) if age_s and age_s.isdigit() else 99999
            if replay_v == "0" and age_v < 1500:
                consecutive_live += 1
                if consecutive_live >= 2:
                    break
            else:
                consecutive_live = 0
        if consecutive_live < 2:
            raise TimeoutError("60s 内未进入实时稳态 (age_ms < 1500)")
        logger.log("已进入 2s 准实时稳态，开始 75 秒稳态与 16 条批写严格观测...")

        # 阶段 6: 75 秒稳态与 16 条批写严格观测（每 5s 查询 SD）
        monitor.drain_queues()
        sd_samples = []
        monitor.send_cmd("SD")
        sd_first = monitor.wait_for_status("SD ", timeout=6.0)
        if sd_first:
            sd_samples.append((time.monotonic(), sd_first))

        steady_telem = []
        obs_start = time.monotonic()
        obs_duration = 75.0
        next_sd_poll = obs_start + 5.0
        while time.monotonic() - obs_start < obs_duration:
            now = time.monotonic()
            if now >= next_sd_poll:
                monitor.send_cmd("SD")
                next_sd_poll += 5.0
            try:
                ts, txt = monitor.telemetry_queue.get(timeout=0.3)
                if extract_field(txt, "replay") == "0":
                    steady_telem.append((ts, txt))
            except queue.Empty:
                pass
            while not monitor.status_queue.empty():
                ts, st = monitor.status_queue.get_nowait()
                if st.startswith("SD "):
                    sd_samples.append((ts, st))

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

        while not monitor.telemetry_queue.empty():
            ts, txt = monitor.telemetry_queue.get_nowait()
            if extract_field(txt, "replay") == "0":
                steady_telem.append((ts, txt))

        # 汇总与严格校验
        logger.log("=== [阶段 7] v2.1.2 严格零 FAIL 验收汇总 ===")
        intervals = [
            steady_telem[i][0] - steady_telem[i - 1][0]
            for i in range(1, len(steady_telem))
        ]
        avg_int = sum(intervals) / len(intervals) if intervals else 0.0
        min_int = min(intervals) if intervals else 0.0
        max_int = max(intervals) if intervals else 0.0

        arch_list = [int(extract_field(s, "arch_id") or 0) for _, s in sd_samples]
        pend_list = [int(extract_field(s, "pend") or 0) for _, s in sd_samples]
        arch_deltas = [arch_list[i] - arch_list[i - 1] for i in range(1, len(arch_list))]
        max_arch_jump = max(arch_deltas) if arch_deltas else 0
        max_pend = max(pend_list) if pend_list else 0

        logger.log(f"OTA 耗时            : {ota_elapsed:.2f} s")
        logger.log(f"固件版本            : {confirmed_ver}")
        logger.log(f"TIME 非法测试回复   : {time_invalid_reply}")
        logger.log(f"TIME 校时测试回复   : {time_ok_reply}")
        logger.log(f"结束 TIME           : {time_final}")
        logger.log(f"结束 STATUS         : {status_final}")
        logger.log(f"结束 SD             : {sd_final}")
        logger.log(f"稳态遥测            : {len(steady_telem)} 条, 平均间隔 {avg_int:.2f}s (min={min_int:.2f}s, max={max_int:.2f}s)")
        logger.log(f"SD arch_id 轨迹     : {' -> '.join(str(x) for x in arch_list)}")
        logger.log(f"SD pend 轨迹        : {' -> '.join(str(x) for x in pend_list)}")
        logger.log(f"批写统计            : max_pend={max_pend}, max_arch_jump={max_arch_jump}")

        sd_states_ok = all(extract_field(s, "state") == "OK" for _, s in sd_samples)
        sd_clk_ok = all(extract_field(s, "clk") == "1" for _, s in sd_samples)
        sd_trunc_ok = all(extract_field(s, "trunc") == "0" for _, s in sd_samples)
        sd_ioerr_ok = all(extract_field(s, "ioerr") == "0" for _, s in sd_samples)
        sd_gap_ok = all(extract_field(s, "gap") == "0" for _, s in sd_samples)

        checks = [
            ("VERSION fw=2.1.2 & CONFIRMED", "fw=2.1.2" in confirmed_ver and "ota=CONFIRMED" in confirmed_ver),
            ("TIME 拒绝非法范围 (INVALID)", time_invalid_reply is not None and "INVALID" in time_invalid_reply),
            ("TIME 合法校时成功 (OK)", time_ok_reply is not None and "result=OK" in time_ok_reply),
            ("TIME lse=1 & valid=1 & iwdg=0",
             extract_field(time_final, "lse") == "1"
             and extract_field(time_final, "valid") == "1"
             and extract_field(time_final, "iwdg") == "0"),
            ("稳态遥测 >= 32 条", len(steady_telem) >= 32),
            ("稳态平均间隔 1.85s~2.15s", 1.85 <= avg_int <= 2.15),
            ("SD 全程 state=OK & clk=1", sd_states_ok and sd_clk_ok and len(sd_samples) > 0),
            ("SD 全程 trunc=0 & ioerr=0 & gap=0", sd_trunc_ok and sd_ioerr_ok and sd_gap_ok),
            ("16条批写攒批现象生效 (max_pend>=8 且单步跳跃>=14)", max_pend >= 8 and max_arch_jump >= 14),
            ("总归档增量 >= 16", len(arch_list) >= 2 and (arch_list[-1] - arch_list[0]) >= 16),
        ]

        all_ok = True
        for name, ok in checks:
            logger.log(f"检查项 [{name}]: {'PASS' if ok else 'FAIL'}")
            if not ok:
                all_ok = False

        if not all_ok:
            exit_code = 2
            logger.log("最终结论: 存在未通过项，请排查！")
        else:
            logger.log("最终结论: v2.1.2 全部 10 项严格真机验收 100% PASS！")
    except Exception as exc:
        logger.log(f"[ERROR] 验收异常: {exc}")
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
