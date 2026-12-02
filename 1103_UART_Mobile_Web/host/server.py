#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
上位机：串口上报采集 + 本地缓存 + HTTP 服务（实验七）

职责：
  1. 后台线程独占串口，按 LF 组包，解析 ENV / ERR / ACK / TIME 四类文本消息；
  2. 缓存“最新有效样本 + 接收时间”，历史最多 180 条，进程重启即清空；
  3. 传感器失败(ERR)保留旧值并标错；超过 7 秒无有效样本标记 stale=true；
     串口断开 connected=false，网页不得显示“正常”；
  4. HTTP 服务监听 0.0.0.0:8765：
        GET  /            -> 手机页面
        GET  /api/data    -> 缓存与状态（网页每秒读，绝不重新打开串口/重新采样）
        POST /api/sync    -> 安排校时任务，立即返回 202（只表示“已排队”）
  5. 校时事务（后台任务，3 秒截止）：
        0xFF 探测补齐边界 -> 发 7 字节电脑本地日期时间 -> 等 TIME,OK 确认；
        探测阶段的 INVALID 是正常步骤，只有实际日期包的 TIME 才决定成败。

启动：
  py -m pip install -r requirements.txt
  py server.py --list                       # 列出串口
  py server.py --port COM3                  # 真实硬件
  py server.py --simulate                   # 软件模拟（无硬件验证）
  py server.py --simulate --sim-fail-after 8 --sim-drop-after 15   # 故障/断线演练
"""
import argparse
import json
import os
import queue
import sys
import threading
import time
from collections import deque
from datetime import datetime

# pyserial 只在“真实硬件”模式需要；模拟模式不依赖它，避免无库时无法验证。
serial = None
list_ports = None
try:
    import serial as _serial
    from serial.tools import list_ports as _list_ports
    serial = _serial
    list_ports = _list_ports
except ImportError:
    pass

from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler

HOST_DIR = os.path.dirname(os.path.abspath(__file__))
WEB_DIR = os.path.join(HOST_DIR, "web")

STALE_SECONDS = 7.0          # 超过 7 秒无有效样本 -> stale
HISTORY_MAX = 180            # 历史最多 180 条，重启不保留
SYNC_DEADLINE = 3.0         # 校时事务 3 秒截止
PROBE_MAX = 9                # 0xFF 探测最多发几次（对齐 7 字节边界）

WEEK_CN = ["", "周一", "周二", "周三", "周四", "周五", "周六", "周日"]

# ---------------------------------------------------------------------------
# 共享状态：所有字段由后台串口线程 / 校时任务写，HTTP 线程只读快照
# ---------------------------------------------------------------------------
class Store:
    def __init__(self):
        self.lock = threading.Lock()
        self.connected = False
        self.port = ""
        self.mode = "unknown"          # "hardware" / "simulate"
        self.started = time.time()
        self.latest = None             # {"seq","temp","humi","recv_iso","recv_epoch"}
        self.history = deque(maxlen=HISTORY_MAX)
        self.sensor_status = "UNKNOWN"  # OK / FAIL / UNKNOWN
        self.sensor_code = 0
        self.last_valid_epoch = 0.0    # 最近一次有效 ENV 的接收时刻
        self.last_seq = -1
        self.total_env = 0
        self.total_err = 0
        self.last_ack = None
        self.good_time = 0
        self.bad_time = 0
        # 校时事务状态
        self.sync_state = "idle"       # idle / queued / running / success / fail
        self.sync_detail = ""
        self.sync_at = None
        self.sync_result_time = None
        self.sync_probe_invalid = 0    # 探测阶段收到的 INVALID 次数（正常步骤）
        self.sync_target = None        # 计划写入的电脑日期时间
        self.sync_queue = queue.Queue()

    def snapshot(self):
        """给网页的只读快照；网页只调用它，不碰串口。"""
        with self.lock:
            now = time.time()
            age = None if self.last_valid_epoch == 0 else round(now - self.last_valid_epoch, 2)
            stale = (self.last_valid_epoch == 0) or (age > STALE_SECONDS)
            return {
                "server_time": datetime.now().strftime("%Y-%m-%d %H:%M:%S"),
                "connected": self.connected,
                "port": self.port,
                "mode": self.mode,
                "sensor_status": self.sensor_status,
                "sensor_code": self.sensor_code,
                "stale": stale,
                "age_seconds": age,
                "latest": self.latest,
                "history_count": len(self.history),
                "history": list(self.history),
                "total_env": self.total_env,
                "total_err": self.total_err,
                "last_ack": self.last_ack,
                "good_time": self.good_time,
                "bad_time": self.bad_time,
                "uptime": round(now - self.started, 1),
                "sync": {
                    "state": self.sync_state,
                    "detail": self.sync_detail,
                    "queued_at": self.sync_at,
                    "result_time": self.sync_result_time,
                    "probe_invalid": self.sync_probe_invalid,
                    "target": self.sync_target,
                },
            }

    # ---- 消息处理 ---------------------------------------------------------
    def on_line(self, line):
        line = line.strip()
        if not line:
            return
        parts = line.split(",")
        kind = parts[0].upper()
        try:
            if kind == "ENV" and len(parts) == 5 and parts[4].upper() == "OK":
                seq = int(parts[1]); temp = float(parts[2]); humi = float(parts[3])
                recv = time.time()
                sample = {
                    "seq": seq, "temp": temp, "humi": humi,
                    "recv_iso": datetime.fromtimestamp(recv).strftime("%Y-%m-%d %H:%M:%S"),
                    "recv_epoch": round(recv, 3),
                }
                with self.lock:
                    # 序号回退说明开发板重启 -> 清掉旧校时提示（课件第10页）
                    if seq < self.last_seq:
                        self.sync_state = "idle"
                        self.sync_detail = "设备重启，已清除旧校时提示"
                        self.history.clear()
                    self.last_seq = seq
                    self.latest = sample
                    self.history.append(sample)
                    self.last_valid_epoch = recv
                    self.sensor_status = "OK"
                    self.sensor_code = 0
                    self.total_env += 1
            elif kind == "ERR" and len(parts) >= 2:
                code = int(parts[2]) if len(parts) >= 3 else 0
                with self.lock:
                    # 失败保留旧值：latest 不动，只标错
                    self.sensor_status = "FAIL"
                    self.sensor_code = code
                    self.total_err += 1
            elif kind == "ACK" and len(parts) == 2:
                with self.lock:
                    self.last_ack = int(parts[1])
                self.sync_queue.put(("ACK", int(parts[1])))
            elif kind == "TIME" and len(parts) == 2:
                res = parts[1].upper()
                with self.lock:
                    if res == "OK":
                        self.good_time += 1
                    else:
                        self.bad_time += 1
                    # 只把 TIME 交给校时任务；探测阶段的 INVALID 由任务自行甄别
                self.sync_queue.put(("TIME", res))
            else:
                # 开机信息等其它文本，忽略（不改变有效样本状态）
                pass
        except (ValueError, IndexError):
            pass


# ---------------------------------------------------------------------------
# 数据源：真实串口 或 软件模拟。两者都通过 on_line 把文本行喂给 Store
# ---------------------------------------------------------------------------
class SerialSource:
    def __init__(self, store, port=None, baud=115200):
        self.store = store
        self.port = port
        self.baud = baud
        self.ser = None
        self.alive = True
        self.write_lock = threading.Lock()
        self.thread = threading.Thread(target=self._run, daemon=True)

    def start(self):
        if not self.port:
            raise RuntimeError("未指定串口")
        self.ser = serial.Serial(self.port, self.baud, timeout=0.2)
        with self.store.lock:
            self.store.connected = True
            self.store.port = self.port
            self.store.mode = "hardware"
        self.thread.start()

    def _run(self):
        buf = bytearray()
        while self.alive:
            try:
                chunk = self.ser.read(128) if self.ser else b""
                if not chunk:
                    continue
                buf.extend(chunk)
                while b"\n" in buf:
                    raw, _, buf = buf.partition(b"\n")
                    self.store.on_line(raw.decode("ascii", "ignore"))
            except Exception:
                # USB 断开：只标状态，不停止本地业务，后台持续尝试重连
                with self.store.lock:
                    self.store.connected = False
                time.sleep(1.0)
                self._reconnect()
        with self.store.lock:
            self.store.connected = False

    def _reconnect(self):
        try:
            if self.ser:
                try:
                    self.ser.close()
                except Exception:
                    pass
            self.ser = serial.Serial(self.port, self.baud, timeout=0.2)
            with self.store.lock:
                self.store.connected = True
        except Exception:
            pass

    def write(self, data):
        with self.write_lock:
            if self.ser and self.ser.is_open:
                self.ser.write(data)
                return True
        return False

    def stop(self):
        self.alive = False
        try:
            if self.ser:
                self.ser.close()
        except Exception:
            pass


class SimSource:
    """软件模拟开发板：验证上位机/网页/校时全部逻辑，无需硬件。"""

    def __init__(self, store, fail_after=None, drop_after=None, initial_pos=0):
        self.store = store
        self.fail_after = fail_after
        self.drop_after = drop_after
        self.pos = initial_pos      # 模拟 7 字节接收错位，用于验证探测对齐
        self.packet = [0] * 7
        self.ack = 0
        self.alive = True
        self.start_t = time.time()
        self.thread = threading.Thread(target=self._run, daemon=True)

    def start(self):
        with self.store.lock:
            self.store.connected = True
            self.store.port = "SIM"
            self.store.mode = "simulate"
        self.thread.start()

    def _emit(self, text):
        self.store.on_line(text)

    def _run(self):
        time.sleep(2.0)             # 上电等待 2s
        seq = 0
        while self.alive:
            elapsed = time.time() - self.start_t
            # 断线演练：断开 6 秒再自动恢复
            if self.drop_after and elapsed >= self.drop_after and elapsed < self.drop_after + 6:
                with self.store.lock:
                    self.store.connected = False
                time.sleep(0.5)
                continue
            with self.store.lock:
                if not self.store.connected:
                    self.store.connected = True
            if self.fail_after and elapsed >= self.fail_after:
                self._emit("ERR,DHT11,3")
            else:
                seq += 1
                temp = 20.0 + (seq % 12) * 0.5
                humi = 50.0 + (seq % 20)
                self._emit("ENV,%d,%.1f,%.1f,OK" % (seq, temp, humi))
            time.sleep(2.0)

    def write(self, data):
        """模拟固件 App_Byte：每字节回 ACK，收满 7 字节按范围检查回 TIME。"""
        for b in data:
            self.ack = (self.ack + 1) % 256
            self._emit("ACK,%d" % self.ack)
            self.packet[self.pos] = b
            self.pos += 1
            if self.pos == 7:
                self.pos = 0
                self._emit("TIME,%s" % ("OK" if self.valid(self.packet) else "INVALID"))
        return True

    @staticmethod
    def valid(p):
        y, m, d, w, hh, mm, ss = p
        mdays = [0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31]
        md = 29 if (m == 2 and y % 4 == 0) else mdays[m] if 1 <= m <= 12 else 0
        return (1 <= m <= 12 and 1 <= d <= md and 1 <= w <= 7 and
                hh < 24 and mm < 60 and ss < 60)

    def stop(self):
        self.alive = False


# ---------------------------------------------------------------------------
# 校时事务：探测边界 -> 发 7 字节电脑日期 -> 等 TIME,OK
# ---------------------------------------------------------------------------
def do_sync(store, source):
    """在后台线程执行；HTTP 只负责排队，202 不代表校时成功。"""
    with store.lock:
        store.sync_state = "running"
        store.sync_detail = "校时任务开始"
        store.sync_probe_invalid = 0

    def set_state(state, detail):
        with store.lock:
            store.sync_state = state
            store.sync_detail = detail
            store.sync_result_time = time.time() if state in ("success", "fail") else None

    # 先清空积压的 ACK/TIME，避免旧消息干扰本次事务
    while not store.sync_queue.empty():
        try:
            store.sync_queue.get_nowait()
        except queue.Empty:
            break

    deadline = time.monotonic() + SYNC_DEADLINE

    def wait_msg(timeout):
        try:
            return store.sync_queue.get(timeout=max(0.0, min(timeout, deadline - time.monotonic())))
        except queue.Empty:
            return None

    # ---- 阶段 1：0xFF 探测，把接收端 7 字节边界对齐 ------------------------
    # 每个探测字节必然回一条 ACK；当某一字节让接收端凑满 7 字节时，
    # 会额外回一条 TIME,INVALID（探测阶段的 INVALID 属正常步骤）。
    # 收到 TIME 即说明边界刚刚对齐（pos 归零），可发真实日期包。
    probe_time_seen = False
    for i in range(PROBE_MAX):
        source.write(bytes([0xFF]))
        # 第一条：ACK 或 TIME
        msg = wait_msg(0.5)
        if msg and msg[0] == "TIME":
            with store.lock:
                store.sync_probe_invalid += 1
            probe_time_seen = True
            break
        # 同一字节可能还回一条 TIME，短等确认
        msg2 = wait_msg(0.06)
        if msg2 and msg2[0] == "TIME":
            with store.lock:
                store.sync_probe_invalid += 1
            probe_time_seen = True
            break
    if not probe_time_seen:
        set_state("fail", "0xFF 探测未收到 TIME，边界未对齐")
        return

    # 清掉探测阶段残留的 ACK，避免干扰真实日期包的确认判断
    while not store.sync_queue.empty():
        try:
            store.sync_queue.get_nowait()
        except queue.Empty:
            break

    # ---- 阶段 2：发送电脑本地日期时间 7 字节 ------------------------------
    now = datetime.now()
    pkt = bytes([now.year % 100, now.month, now.day, now.isoweekday(),
                 now.hour, now.minute, now.second])
    target = "%04d-%02d-%02d %s %02d:%02d:%02d" % (
        now.year, now.month, now.day, WEEK_CN[now.isoweekday()],
        now.hour, now.minute, now.second)
    with store.lock:
        store.sync_target = target
    set_state("running", "已发 7 字节电脑日期，等待开发板确认")
    source.write(pkt)

    # ---- 阶段 3：等 TIME，只看实际日期包的确认 ----------------------------
    while time.monotonic() < deadline:
        msg = wait_msg(deadline - time.monotonic())
        if msg is None:
            break
        if msg[0] == "TIME":
            if msg[1] == "OK":
                set_state("success", "开发板返回 TIME,OK，校时成功")
            else:
                set_state("fail", "开发板返回 TIME,INVALID，日期被拒绝")
            return
    if time.monotonic() >= deadline:
        set_state("fail", "校时事务 3 秒超时，未收到 TIME 确认")


# ---------------------------------------------------------------------------
# HTTP 服务
# ---------------------------------------------------------------------------
def make_handler(store, source):
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            sys.stderr.write("[HTTP] " + (fmt % args) + "\n")

        def _send(self, code, body, ctype):
            data = body.encode("utf-8") if isinstance(body, str) else body
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(data)

        def do_GET(self):
            path = self.path.split("?")[0]
            if path == "/api/data":
                self._send(200, json.dumps(store.snapshot(), ensure_ascii=False),
                           "application/json; charset=utf-8")
            elif path in ("/", "/index.html"):
                fp = os.path.join(WEB_DIR, "index.html")
                try:
                    with open(fp, "rb") as f:
                        self._send(200, f.read(), "text/html; charset=utf-8")
                except FileNotFoundError:
                    self._send(404, "index.html not found", "text/plain; charset=utf-8")
            elif path == "/api/health":
                self._send(200, json.dumps({"ok": True, "uptime": store.snapshot()["uptime"]}),
                           "application/json; charset=utf-8")
            else:
                self._send(404, "not found", "text/plain; charset=utf-8")

        def do_POST(self):
            path = self.path.split("?")[0]
            if path == "/api/sync":
                # 只安排任务，立即 202。前端不得把 202 当成校时成功。
                with store.lock:
                    store.sync_state = "queued"
                    store.sync_detail = "请求已排队，等待后台探测开发板"
                    store.sync_at = time.strftime("%Y-%m-%d %H:%M:%S")
                    store.sync_result_time = None
                threading.Thread(target=do_sync, args=(store, source), daemon=True).start()
                body = json.dumps({"status": "queued", "http": 202,
                                   "note": "202 仅表示已排队，校时结果请查看 sync.state"},
                                  ensure_ascii=False)
                self._send(202, body, "application/json; charset=utf-8")
            else:
                self._send(404, "not found", "text/plain; charset=utf-8")

    return Handler


def list_ports_cmd():
    print("可用串口：")
    found = False
    if list_ports:
        for p in list_ports.comports():
            print("  %s  %s" % (p.device, p.description))
            found = True
    if not found:
        print("  （未检测到串口；可先用 --simulate 验证上位机与网页）")


def main():
    ap = argparse.ArgumentParser(description="串口上报采集与手机网页监测上位机")
    ap.add_argument("--list", action="store_true", help="列出可用串口后退出")
    ap.add_argument("--port", default=None, help="串口号，如 COM3 或 /dev/ttyACM0")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--http-port", type=int, default=8765)
    ap.add_argument("--bind", default="0.0.0.0", help="监听地址，默认 0.0.0.0")
    ap.add_argument("--simulate", action="store_true", help="软件模拟开发板（无硬件验证）")
    ap.add_argument("--sim-fail-after", type=float, default=None, help="模拟多少秒后传感器失败")
    ap.add_argument("--sim-drop-after", type=float, default=None, help="模拟多少秒后串口断开 6 秒")
    ap.add_argument("--sim-initial-pos", type=int, default=0, help="模拟初始接收错位字节数 0~6")
    args = ap.parse_args()

    if args.list:
        list_ports_cmd()
        return

    store = Store()
    if args.simulate:
        source = SimSource(store, args.sim_fail_after, args.sim_drop_after,
                           max(0, min(6, args.sim_initial_pos)))
        source.start()
        print("模式：软件模拟（SIM），无需硬件")
    else:
        if serial is None:
            print("错误：缺少 pyserial。请先运行 py -m pip install -r requirements.txt，")
            print("      或先用 --simulate 验证上位机与网页。")
            sys.exit(2)
        if not args.port:
            print("错误：请指定 --port，或使用 --simulate。用 --list 查看串口。")
            sys.exit(2)
        source = SerialSource(store, args.port, args.baud)
        try:
            source.start()
        except Exception as e:
            print("打开串口失败：%s" % e)
            sys.exit(1)
        print("模式：真实硬件，串口 %s @ %d" % (args.port, args.baud))

    server = ThreadingHTTPServer((args.bind, args.http_port), make_handler(store, source))
    print("HTTP 服务：http://127.0.0.1:%d/   （手机：http://电脑局域网IP:%d/）" %
          (args.http_port, args.http_port))
    print("监听 %s:%d，Ctrl+C 退出" % (args.bind, args.http_port))
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        source.stop()
        server.server_close()
        print("已退出")


if __name__ == "__main__":
    main()
