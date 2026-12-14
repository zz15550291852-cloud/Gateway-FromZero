"""Gateway_FromZero v2.1.0 存量排空 + 实时 2s 遥测与 SD 增量落盘续测脚本。"""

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

import paho.mqtt.client as mqtt

PROJECT_DIR = Path(__file__).resolve().parents[2] / "01_最新源码_App_v2.1.2"
LOG_PATH = Path(__file__).resolve().parent.parent / "TF卡与v2.1.2验收" / "v2_1_0_SD持续归档续测日志.txt"

HOST = "192.168.10.100"
MQTT_PORT = 1883
CMD_TOPIC = "gw/01/cmd"
STATUS_TOPIC = "gw/01/status"
TELEMETRY_TOPIC = "gw/01/telemetry"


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
        logger.log(f"检测到 {HOST}:{MQTT_PORT} 已有 MQTT Broker 在运行，直接复用。")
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
        self.ack_count = 0
        self.client = mqtt.Client(
            mqtt.CallbackAPIVersion.VERSION2,
            client_id=f"verify-sd-stream-{time.time_ns()}",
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
            self.logger.log(f"[TELEM]  {text}")
            self.telemetry_queue.put((now, text))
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

    def drain_status(self):
        while not self.status_queue.empty():
            self.status_queue.get_nowait()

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
        logger.log("=== V2.0 模块 B (v2.1.0) 带 ACK 闭环 SD 持续归档续测开始 ===")
        broker_proc = start_broker_if_needed(logger)
        monitor = MqttMonitor(logger)
        monitor.start()

        # 初始状态检查：先等待板子上线发来至少一条消息，再重试查询 VERSION
        logger.log("--- [初始查询] 等待板子上报并查询 VERSION / TIME / STATUS / SD ---")
        ver_init = None
        for _ in range(4):
            monitor.send_cmd("VERSION")
            ver_init = monitor.wait_for_status("VERSION ", timeout=5.0)
            if ver_init:
                break
        monitor.send_cmd("TIME")
        time_init = monitor.wait_for_status("TIME ", timeout=6.0)
        monitor.send_cmd("STATUS")
        status_init = monitor.wait_for_status("STATUS ", timeout=6.0)
        monitor.send_cmd("SD")
        sd_init = monitor.wait_for_status("SD ", timeout=6.0)

        if not ver_init or "fw=2.1.0" not in ver_init or "ota=CONFIRMED" not in ver_init:
            raise RuntimeError(f"固件版本异常: {ver_init}")

        # 阶段 A: 排空历史未 ACK 队列，等待首条 replay=0 且 seq > 3296
        logger.log("--- [阶段 A] 自动回发 ACK 排空历史队列，等待首条 replay=0 且 seq > 3296 (最多 90s) ---")
        drain_start = time.monotonic()
        drain_deadline = drain_start + 90.0
        drained_count = 0
        first_live = None
        while time.monotonic() < drain_deadline:
            try:
                ts, txt = monitor.telemetry_queue.get(timeout=0.5)
            except queue.Empty:
                continue
            seq_str = extract_field(txt, "seq")
            replay_str = extract_field(txt, "replay")
            seq_val = int(seq_str) if seq_str and seq_str.isdigit() else 0
            if replay_str == "0" and seq_val > 3296:
                first_live = (ts, txt, seq_val)
                break
            drained_count += 1

        if first_live is None:
            raise TimeoutError("90s 内未排空进入 replay=0 且 seq > 3296 实时上报阶段")

        drain_elapsed = first_live[0] - drain_start
        logger.log(
            f"排空完成: 耗时 {drain_elapsed:.2f}s, 排空重放 {drained_count} 条, "
            f"首条实时记录 seq={first_live[2]}"
        )

        monitor.drain_status()
        monitor.send_cmd("SD")
        sd_live_start = monitor.wait_for_status("SD ", timeout=6.0)
        arch_id_live_start_str = extract_field(sd_live_start, "arch_id")
        arch_id_live_start = int(arch_id_live_start_str) if arch_id_live_start_str else 0

        # 阶段 B: 实时 2s 采集 + SD 增量落盘观测 70 秒
        logger.log("--- [阶段 B] 实时 2s 采集与 SD 增量落盘观测 (持续 70s, 每 10s 查询 SD) ---")
        sd_samples = []
        if sd_live_start:
            sd_samples.append((time.monotonic(), sd_live_start))

        live_records = [(first_live[0], first_live[1])]
        obs_start = time.monotonic()
        obs_duration = 70.0
        next_sd_poll = obs_start + 10.0

        while time.monotonic() - obs_start < obs_duration:
            now = time.monotonic()
            if now >= next_sd_poll:
                monitor.send_cmd("SD")
                next_sd_poll += 10.0
            try:
                ts, txt = monitor.telemetry_queue.get(timeout=0.3)
                live_records.append((ts, txt))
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
            live_records.append(monitor.telemetry_queue.get_nowait())

        # 汇总统计
        logger.log("=== [阶段 C] 关键验收指标汇总 ===")
        logger.log(f"初始 VERSION        : {ver_init}")
        logger.log(f"初始 TIME           : {time_init}")
        logger.log(f"结束 TIME           : {time_final}")
        logger.log(f"初始 STATUS         : {status_init}")
        logger.log(f"结束 STATUS         : {status_final}")
        logger.log(f"初始 SD             : {sd_init}")
        logger.log(f"实时起跑 SD         : {sd_live_start}")
        logger.log(f"结束 SD             : {sd_final}")
        logger.log(f"共回发 ACK 次数     : {monitor.ack_count}")

        intervals = [
            live_records[i][0] - live_records[i - 1][0]
            for i in range(1, len(live_records))
        ]
        avg_int = sum(intervals) / len(intervals) if intervals else 0.0
        min_int = min(intervals) if intervals else 0.0
        max_int = max(intervals) if intervals else 0.0
        logger.log(
            f"阶段 B 实时遥测     : {len(live_records)} 条, 平均间隔 {avg_int:.2f} s "
            f"(min={min_int:.2f}s, max={max_int:.2f}s)"
        )

        sd_states_ok = all(extract_field(s, "state") == "OK" for _, s in sd_samples)
        sd_clk_ok = all(extract_field(s, "clk") == "1" for _, s in sd_samples)
        sd_trunc_ok = all(extract_field(s, "trunc") == "0" for _, s in sd_samples)
        sd_ioerr_ok = all(extract_field(s, "ioerr") == "0" for _, s in sd_samples)
        sd_gap_ok = all(extract_field(s, "gap") == "0" for _, s in sd_samples)

        arch_id_end_str = extract_field(sd_final, "arch_id")
        arch_id_end = int(arch_id_end_str) if arch_id_end_str else 0
        pend_end = extract_field(sd_final, "pend")
        free_mb_end = extract_field(sd_final, "free_mb")
        iwdg_final = extract_field(time_final, "iwdg")
        lse_final = extract_field(time_final, "lse")
        valid_final = extract_field(time_final, "valid")

        arch_seq = [extract_field(s, "arch_id") for _, s in sd_samples]
        pend_seq = [extract_field(s, "pend") for _, s in sd_samples]
        logger.log(f"SD arch_id 轨迹     : {' -> '.join(str(x) for x in arch_seq)}")
        logger.log(f"SD pend 轨迹        : {' -> '.join(str(x) for x in pend_seq)}")

        checks = [
            ("VERSION fw=2.1.0 & CONFIRMED", "fw=2.1.0" in ver_init and "ota=CONFIRMED" in ver_init),
            ("排空进入 replay=0 & seq>3296", first_live is not None),
            ("阶段 B 实时遥测 >= 28 条", len(live_records) >= 28),
            ("阶段 B 平均间隔 1.8s~2.3s", 1.8 <= avg_int <= 2.3),
            ("SD 全程 state=OK", sd_states_ok and len(sd_samples) > 0),
            ("SD 全程 clk=1", sd_clk_ok and len(sd_samples) > 0),
            ("SD 全程 trunc=0", sd_trunc_ok and len(sd_samples) > 0),
            ("SD 全程 ioerr=0", sd_ioerr_ok and len(sd_samples) > 0),
            ("SD 全程 gap=0", sd_gap_ok and len(sd_samples) > 0),
            ("arch_id 突破 3296 且阶段 B 有增量", arch_id_end > max(3296, arch_id_live_start)),
            ("TIME lse=1 & valid=1 & iwdg=0", lse_final == "1" and valid_final == "1" and iwdg_final == "0"),
        ]
        all_ok = True
        for name, ok in checks:
            logger.log(f"检查项 [{name}]: {'PASS' if ok else 'FAIL'}")
            if not ok:
                all_ok = False

        logger.log(
            f"最终状态: arch_id={arch_id_live_start}->{arch_id_end}, "
            f"pend={pend_end}, free_mb={free_mb_end}, iwdg={iwdg_final}"
        )
        if not all_ok:
            exit_code = 2
            logger.log("最终结论: 部分验收项未达标！")
        else:
            logger.log("最终结论: V2.0 模块 B 存量排空 + 实时 2s 采集 + SD 连续落盘验收全部通过！")
    except Exception as exc:
        logger.log(f"[ERROR] 续测异常中断: {exc}")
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
