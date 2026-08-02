#!/usr/bin/env python3
"""
LBJ log BLE/serial upload tool - GUI
Dual mode: Serial (USB-UART) or BLE (Nordic UART Service)
"""

import sys, os, time, struct, threading, queue, asyncio, datetime, copy
import tkinter as tk
from tkinter import ttk, filedialog, messagebox

RECORD_SIZE = 114
BLE_TX_CHAR = "0000fff1-0000-1000-8000-00805f9b34fb"
BLE_RX_CHAR = "0000fff2-0000-1000-8000-00805f9b34fb"

HAS_BLEAK = False
try:
    import bleak
    HAS_BLEAK = True
except ImportError:
    pass

HAS_SERIAL = False
try:
    import serial, serial.tools.list_ports
    HAS_SERIAL = True
except ImportError:
    pass


def parse_record(data):
    if len(data) != RECORD_SIZE:
        return None
    r = {}
    utc_sec = struct.unpack_from('<I', data, 0x00)[0]
    if utc_sec != 0xFFFFFFFF:
        dt = datetime.datetime.fromtimestamp(utc_sec, datetime.timezone.utc) + datetime.timedelta(hours=8)
        r['time'] = dt.strftime('%Y-%m-%d %H:%M:%S')
    else:
        r['time'] = ''
    has_basic = data[0x08]
    if has_basic == 1:
        r['train_id'] = data[0x09:0x11].split(b'\x00')[0].decode('ascii', errors='ignore')
        spd = struct.unpack_from('<h', data, 0x11)[0]
        r['speed'] = str(spd) if spd != 0xFFFF else ''
        r['km_post'] = data[0x13:0x17].split(b'\x00')[0].decode('ascii', errors='ignore')
        dirm = {1: '下行', 3: '上行'}
        r['direction'] = dirm.get(data[0x17], '')
    else:
        r['train_id'] = r['speed'] = r['km_post'] = r['direction'] = ''
    has_ext = data[0x18]
    if has_ext == 1:
        prefix = data[0x19:0x1D].split(b'\x00')[0].decode('ascii', errors='ignore')
        model = data[0x1F:0x2F].split(b'\x00')[0].decode('ascii', errors='ignore')
        number = data[0x2F:0x37].split(b'\x00')[0].decode('ascii', errors='ignore')
        r['loco'] = f"{prefix}{model}-{number}".strip('-')
        rl = struct.unpack_from('<H', data, 0x37)[0]
        if rl != 0xFFFF and 0 < rl <= 32:
            try:
                r['route'] = data[0x39:0x39 + rl].decode('gbk', errors='ignore').strip('\x00').strip()
            except:
                r['route'] = ''
        else:
            r['route'] = ''
    else:
        r['loco'] = r['route'] = ''
    lat = struct.unpack_from('<i', data, 0x59)[0]
    lon = struct.unpack_from('<i', data, 0x5D)[0]
    lat_dir = chr(data[0x61]) if data[0x61] not in (0xFF, 0) else ''
    lon_dir = chr(data[0x62]) if data[0x62] not in (0xFF, 0) else ''
    r['gps'] = f"{lat/1e6:.6f}{lat_dir}, {lon/1e6:.6f}{lon_dir}" if lat != 0x80000000 and lon != 0x80000000 else ''
    rssi = struct.unpack_from('<h', data, 0x65)[0]
    r['rssi'] = str(rssi) if rssi != 0x7FFF else ''
    ric = struct.unpack_from('<I', data, 0x67)[0]
    r['ric'] = str(ric) if ric != 0xFFFFFFFF else ''
    seq = struct.unpack_from('<H', data, 0x6D)[0]
    r['seq'] = str(seq) if seq != 0xFFFF else ''
    return r


def record_to_text(r):
    lines = [f"记录 {r['seq']} | {r['time']}"]
    if r['train_id']:
        lines.append(f"  车次: {r['train_id']}  {r['direction']}")
    if r['speed']:
        lines.append(f"  速度: {r['speed']} km/h")
    if r['km_post']:
        lines.append(f"  公里: {r['km_post']} km")
    if r['loco']:
        lines.append(f"  机车: {r['loco']}")
    if r['route']:
        lines.append(f"  线路: {r['route']}")
    if r['gps']:
        lines.append(f"  GPS:  {r['gps']}")
    if r['rssi']:
        lines.append(f"  RSSI: {r['rssi']} dBm")
    if r['ric']:
        lines.append(f"  RIC:  {r['ric']}")
    lines.append('')
    return '\n'.join(lines)


class BleBackend:
    def __init__(self, address, rx_queue, dbg_cb=None):
        self.address = address
        self.client = None
        self.rx_queue = rx_queue
        self.dbg_cb = dbg_cb

    def _dbg(self, msg):
        if self.dbg_cb:
            self.dbg_cb(msg)

    async def connect(self):
        self.client = bleak.BleakClient(self.address, timeout=15)
        await self.client.connect()
        self._dbg(f"  BLE connected, MTU={self.client.mtu_size}")
        await self.client.start_notify(BLE_TX_CHAR, self._notify_handler)
        self._dbg("  Notify subscribed on FFF1")
        return True

    async def disconnect(self):
        if self.client and self.client.is_connected:
            try:
                await self.client.stop_notify(BLE_TX_CHAR)
            except:
                pass
            await self.client.disconnect()

    async def write(self, data):
        if self.client and self.client.is_connected:
            self._dbg(f"  >> write {len(data)}B: {data[:40]}")
            await self.client.write_gatt_char(BLE_RX_CHAR, data, response=True)
            self._dbg("  << write done")

    def _notify_handler(self, sender, data):
        self._dbg(f"  NOTIFY {len(data)}B: {data[:40].hex()}")
        self.rx_queue.put(copy.copy(data))


def _ble_worker(address, cmd_queue, rx_queue, status_cb, dbg_cb):
    async def run():
        backend = BleBackend(address, rx_queue, dbg_cb)
        status_cb("connecting")
        try:
            await backend.connect()
            status_cb("connected")
        except Exception as e:
            status_cb(f"error:{e}")
            return
        try:
            while True:
                try:
                    cmd = cmd_queue.get(timeout=0.05)
                except:
                    cmd = None
                if cmd == "disconnect":
                    break
                if cmd and cmd.startswith("write:"):
                    await backend.write(cmd[6:].encode())
        finally:
            try:
                await backend.disconnect()
            except:
                pass
            status_cb("disconnected")
    asyncio.run(run())


class UploaderGUI:
    def __init__(self, root):
        self.root = root
        root.title("LBJ log uploader")
        root.geometry("800x640")
        root.resizable(True, True)

        self.mode = tk.StringVar(value="ble")
        self.ser = None
        self.records = []
        self.running = False

        self.ble_cmd_queue = queue.Queue()
        self.ble_rx_queue = queue.Queue()
        self.ble_thread = None
        self.ble_connected = False
        self.ble_rx_buf = bytearray()
        self.ble_rx_lock = threading.Lock()

        self._build_ui()
        self._poll_ble_rx()

    def _log(self, msg):
        now = datetime.datetime.now().strftime('%H:%M:%S')
        self.txt_log.insert(tk.END, f"[{now}] {msg}\n")
        self.txt_log.see(tk.END)
        self.root.update_idletasks()

    def _ble_dbg(self, msg):
        self.txt_log.insert(tk.END, f"    {msg}\n")
        self.txt_log.see(tk.END)
        self.root.update_idletasks()

    def _build_ui(self):
        frm_mode = ttk.Frame(self.root, padding=4)
        frm_mode.pack(fill=tk.X)
        ttk.Label(frm_mode, text="Mode:").pack(side=tk.LEFT)
        rb_s = ttk.Radiobutton(frm_mode, text="Serial", variable=self.mode, value="serial",
                                command=self._switch_mode)
        rb_s.pack(side=tk.LEFT, padx=4)
        has_ble = 'B' if HAS_BLEAK else ' (no bleak)'
        rb_b = ttk.Radiobutton(frm_mode, text=f"BLE{has_ble}", variable=self.mode, value="ble",
                                command=self._switch_mode)
        rb_b.pack(side=tk.LEFT, padx=4)
        if not HAS_BLEAK:
            rb_b.configure(state=tk.DISABLED)
        if not HAS_SERIAL:
            rb_s.configure(state=tk.DISABLED)

        # serial
        self.frm_serial = ttk.LabelFrame(self.root, text="Serial", padding=4)
        ttk.Label(self.frm_serial, text="Port:").pack(side=tk.LEFT)
        self.port_var = tk.StringVar()
        self.port_cb = ttk.Combobox(self.frm_serial, textvariable=self.port_var, width=28, state='readonly')
        self.port_cb.pack(side=tk.LEFT, padx=4)
        ttk.Button(self.frm_serial, text="Refresh", command=self._refresh_ports, width=6).pack(side=tk.LEFT)
        self.btn_ser = ttk.Button(self.frm_serial, text="Connect", command=self._toggle_serial, width=8)
        self.btn_ser.pack(side=tk.LEFT, padx=6)

        # BLE
        self.frm_ble = ttk.LabelFrame(self.root, text="BLE", padding=4)
        ttk.Label(self.frm_ble, text="Device:").pack(side=tk.LEFT)
        self.ble_addr_var = tk.StringVar()
        ttk.Entry(self.frm_ble, textvariable=self.ble_addr_var, width=22).pack(side=tk.LEFT, padx=4)
        ttk.Button(self.frm_ble, text="Scan", command=self._scan_ble, width=6).pack(side=tk.LEFT)
        self.cb_ble = ttk.Combobox(self.frm_ble, width=30, state='readonly')
        self.cb_ble.pack(side=tk.LEFT, padx=4)
        self.btn_ble = ttk.Button(self.frm_ble, text="Connect", command=self._toggle_ble, width=8)
        self.btn_ble.pack(side=tk.LEFT, padx=4)
        self.lbl_ble = ttk.Label(self.frm_ble, text="---", foreground="gray")
        self.lbl_ble.pack(side=tk.LEFT, padx=2)

        # actions
        frm_a = ttk.Frame(self.root, padding=6)
        frm_a.pack(fill=tk.X)
        ttk.Label(frm_a, text="Records:").pack(side=tk.LEFT)
        self.lbl_cnt = ttk.Label(frm_a, text="?")
        self.lbl_cnt.pack(side=tk.LEFT, padx=2)
        self.btn_read = ttk.Button(frm_a, text="Read All", command=self._read_all, state=tk.DISABLED)
        self.btn_read.pack(side=tk.LEFT, padx=6)
        self.btn_exp = ttk.Button(frm_a, text="Export XLSX", command=self._export, state=tk.DISABLED)
        self.btn_exp.pack(side=tk.LEFT, padx=4)

        self.progress = ttk.Progressbar(self.root, mode='determinate')
        self.progress.pack(fill=tk.X, padx=6, pady=(0, 2))

        frm_l = ttk.Frame(self.root, padding=6)
        frm_l.pack(fill=tk.BOTH, expand=True)
        self.txt_log = tk.Text(frm_l, wrap=tk.WORD, font=('Consolas', 9))
        sc = ttk.Scrollbar(frm_l, orient=tk.VERTICAL, command=self.txt_log.yview)
        self.txt_log.configure(yscrollcommand=sc.set)
        sc.pack(side=tk.RIGHT, fill=tk.Y)
        self.txt_log.pack(fill=tk.BOTH, expand=True)

        self.cb_ble.bind('<<ComboboxSelected>>', self._on_ble_sel)
        self._switch_mode()
        self._refresh_ports()

    def _switch_mode(self):
        if self.mode.get() == "serial":
            self.frm_ble.pack_forget()
            self.frm_serial.pack(fill=tk.X, padx=6, pady=2)
        else:
            self.frm_serial.pack_forget()
            self.frm_ble.pack(fill=tk.X, padx=6, pady=2)

    # serial
    def _refresh_ports(self):
        if not HAS_SERIAL:
            return
        ports = serial.tools.list_ports.comports()
        self.port_cb['values'] = [f"{p.device} - {p.description}" for p in ports]
        if ports:
            self.port_cb.current(0)

    def _toggle_serial(self):
        if self.ser and self.ser.is_open:
            self._ser_disconnect()
        else:
            self._ser_connect()

    def _ser_connect(self):
        raw = self.port_var.get()
        if not raw:
            return messagebox.showwarning("", "Select port first")
        port = raw.split(' - ')[0]
        try:
            self.ser = serial.Serial(port, 921600, timeout=2)
            time.sleep(0.3)
            self.ser.reset_input_buffer()
            self.ser.reset_output_buffer()
            self.btn_ser.configure(text="Disconnect")
            self.btn_read.configure(state=tk.NORMAL)
            self._log(f"Serial connected {port} 921600")
        except Exception as e:
            messagebox.showerror("", str(e))

    def _ser_disconnect(self):
        if self.ser:
            try:
                self.ser.close()
            except:
                pass
            self.ser = None
        self.btn_ser.configure(text="Connect")
        self.btn_read.configure(state=tk.DISABLED)

    # BLE
    def _on_ble_sel(self, evt=None):
        sel = self.cb_ble.get()
        if sel:
            self.ble_addr_var.set(sel.split('  ')[0].strip())

    def _scan_ble(self):
        if not HAS_BLEAK:
            return
        self._log("Scanning BLE...")
        self.cb_ble['values'] = []
        self.cb_ble.set("scanning...")
        self.root.update()

        def scan():
            async def _scan():
                scanner = bleak.BleakScanner()
                await scanner.start()
                await asyncio.sleep(4)
                await scanner.stop()
                return list(scanner.discovered_devices)
            devs = asyncio.run(_scan())
            self.root.after(0, lambda d=devs: self._scan_done(d))

        threading.Thread(target=scan, daemon=True).start()

    def _scan_done(self, devs):
        items = []
        nb_items = []
        other_items = []
        for d in devs:
            label = f"{d.address}  ({d.name or '?'})"
            if d.name and 'NB' in d.name.upper():
                nb_items.append(label)
            else:
                other_items.append(label)
        # NB first
        items = nb_items + other_items
        self.cb_ble['values'] = items
        if nb_items:
            self.cb_ble.current(0)
            self.ble_addr_var.set(nb_items[0].split('  ')[0].strip())
        elif items:
            self.cb_ble.current(0)
            self.ble_addr_var.set(items[0].split('  ')[0].strip())
        self._log(f"Found {len(items)} BLE devices ({len(nb_items)} NB)")

    def _toggle_ble(self):
        if self.ble_connected:
            self._ble_disconnect()
        else:
            self._ble_connect()

    def _ble_connect(self):
        addr = self.ble_addr_var.get().strip()
        if not addr:
            return messagebox.showwarning("", "Enter address or scan")
        self._log(f"Connecting BLE {addr}...")
        self.btn_ble.configure(state=tk.DISABLED)

        self.ble_cmd_queue = queue.Queue()
        self.ble_rx_queue = queue.Queue()
        with self.ble_rx_lock:
            self.ble_rx_buf = bytearray()

        self.ble_thread = threading.Thread(
            target=_ble_worker,
            args=(addr, self.ble_cmd_queue, self.ble_rx_queue,
                  self._ble_status_cb, self._ble_dbg),
            daemon=True
        )
        self.ble_thread.start()

    def _ble_disconnect(self):
        if self.ble_thread and self.ble_thread.is_alive():
            self.ble_cmd_queue.put("disconnect")
            self.ble_thread = None
        else:
            self._ble_status_cb("disconnected")

    def _ble_status_cb(self, status):
        self.root.after(0, lambda s=status: self._on_ble_status(s))

    def _on_ble_status(self, status):
        if status == "connecting":
            self.lbl_ble.configure(text="Connecting...", foreground="blue")
        elif status == "connected":
            self.lbl_ble.configure(text="Connected", foreground="green")
            self.btn_ble.configure(text="Disconnect", state=tk.NORMAL)
            self.ble_connected = True
            self.btn_read.configure(state=tk.NORMAL)
            self._log("BLE connected")
        elif status.startswith("error"):
            self.lbl_ble.configure(text="Failed", foreground="red")
            self.btn_ble.configure(text="Connect", state=tk.NORMAL)
            self.ble_connected = False
            self._log(f"BLE error: {status[6:]}")
        elif status == "disconnected":
            self.lbl_ble.configure(text="---", foreground="gray")
            self.btn_ble.configure(text="Connect", state=tk.NORMAL)
            self.ble_connected = False
            self.btn_read.configure(state=tk.DISABLED)

    def _poll_ble_rx(self):
        try:
            while True:
                data = self.ble_rx_queue.get_nowait()
                with self.ble_rx_lock:
                    self.ble_rx_buf.extend(data)
        except queue.Empty:
            pass
        self.root.after(50, self._poll_ble_rx)

    def _pop_ble_line(self, timeout=6):
        deadline = time.time() + timeout
        while time.time() < deadline:
            with self.ble_rx_lock:
                if b'\n' in self.ble_rx_buf:
                    idx = self.ble_rx_buf.index(b'\n')
                    line = self.ble_rx_buf[:idx].decode(errors='ignore')
                    self.ble_rx_buf = self.ble_rx_buf[idx + 1:]
                    return line
            time.sleep(0.02)
        return None

    # common
    def _set_connected(self, connected):
        st = tk.NORMAL if connected else tk.DISABLED
        self.btn_read.configure(state=st)
        if not connected:
            self.btn_exp.configure(state=tk.DISABLED)

    def _read_all(self):
        if self.running:
            return
        self.running = True
        self.btn_read.configure(state=tk.DISABLED)
        self.progress['value'] = 0
        self.records.clear()
        self._log("Reading all records...")
        if self.mode.get() == "serial":
            threading.Thread(target=self._read_serial, daemon=True).start()
        else:
            threading.Thread(target=self._read_ble, daemon=True).start()

    def _read_serial(self):
        try:
            ser = self.ser
            if not ser or not ser.is_open:
                raise Exception("Serial not connected")
            ser.reset_input_buffer()
            ser.write(b"LBJ_READALL\n")
            line = ser.readline()
            if not line:
                raise Exception("No CNT response")
            text = line.strip().decode(errors='ignore')
            if not text.startswith("[LBJ] CNT="):
                raise Exception(f"Expected CNT, got: {text[:50]}")
            total = int(text.split('=')[1])
            self.root.after(0, lambda: self._log(f"  Total: {total}"))
            self.root.after(0, lambda t=total: self.progress.configure(maximum=t))
            rx = 0
            while rx < total:
                line = ser.readline()
                if not line:
                    continue
                text = line.strip().decode(errors='ignore')
                if text.startswith("[LBJ] DONE"):
                    break
                try:
                    parts = text.split(':')
                    raw = bytes.fromhex(parts[2])
                    r = parse_record(raw)
                    if r:
                        self.records.append(r)
                        rx += 1
                        if rx % 50 == 0:
                            self.root.after(0, lambda v=rx: self.progress.configure(value=v))
                except:
                    pass
            self.root.after(0, lambda v=rx: self.progress.configure(value=rx))
            self.root.after(0, lambda: self._log(f"  Received {len(self.records)} records"))
            self.root.after(0, self._read_done)
        except Exception as e:
            self.root.after(0, lambda: self._log(f"  Error: {e}"))
            self.root.after(0, self._read_done)

    def _read_ble(self):
        try:
            if not self.ble_connected:
                raise Exception("BLE not connected")

            # flush stale data from previous reads
            with self.ble_rx_lock:
                self.ble_rx_buf = bytearray()

            self.ble_cmd_queue.put("write:LBJ_READALL\n")
            self.ble_cmd_queue.put("write:\n")
            self._log("  Sent LBJ_READALL, waiting...")

            # 等待 CNT 行，跳过中间混入的 HB 消息
            resp = None
            while resp is None or not resp.startswith("[LBJ] CNT="):
                resp = self._pop_ble_line(timeout=10)
                if resp is None:
                    raise Exception("No CNT response (timeout)")
                if resp.startswith("[LBJ] DONE") or resp.startswith("[HB]"):
                    self._log(f"  (skipped: {resp[:40]})")
                    resp = None
            total = int(resp.split('=')[1])
            self.root.after(0, lambda: self._log(f"  Total: {total}"))
            self.root.after(0, lambda t=total: self.progress.configure(maximum=t))

            rx = 0
            trigger_tick = time.monotonic()
            while rx < total:
                line = self._pop_ble_line(timeout=0.3)
                if line is None:
                    # 超时: 发触发包迫使 BLE 模块刷出缓存的 Notify
                    if time.monotonic() - trigger_tick > 0.1:
                        self.ble_cmd_queue.put("write:\n")
                        trigger_tick = time.monotonic()
                    continue
                if line.startswith("[LBJ] DONE"):
                    self._log(f"  DONE, got {rx}")
                    break
                # 跳过 HB 等非数据行
                if not line.startswith("REC:"):
                    continue
                try:
                    parts = line.split(':')
                    hex_data = parts[2]
                    if len(hex_data) != RECORD_SIZE * 2:
                        self._log(f"  Skip bad line({len(hex_data)}): {line[:60]}")
                        continue
                    raw = bytes.fromhex(hex_data)
                    r = parse_record(raw)
                    if r:
                        self.records.append(r)
                        rx += 1
                        if rx % 50 == 0:
                            self.root.after(0, lambda v=rx: self.progress.configure(value=v))
                except Exception as e:
                    self._log(f"  Parse fail: {e}")
            self.root.after(0, lambda v=rx: self.progress.configure(value=rx))
            self.root.after(0, lambda: self._log(f"  Got {len(self.records)} records"))
            self.root.after(0, self._read_done)
        except Exception as e:
            self.root.after(0, lambda: self._log(f"  Error: {e}"))
            self.root.after(0, self._read_done)

    def _read_done(self):
        self.running = False
        self.btn_read.configure(state=tk.NORMAL)
        self.lbl_cnt.configure(text=str(len(self.records)))
        if self.records:
            self.btn_exp.configure(state=tk.NORMAL)
            for i, r in enumerate(self.records[:10]):
                self._log(f"  {r.get('time','?'):22s} | {r.get('speed','?'):>4s} km/h")
        else:
            self.btn_exp.configure(state=tk.DISABLED)

    def _export(self):
        if not self.records:
            return messagebox.showinfo("", "No data")
        try:
            import openpyxl
        except ImportError:
            return messagebox.showerror("Export fail", "pip install openpyxl")
        path = filedialog.asksaveasfilename(
            defaultextension=".xlsx",
            filetypes=[("Excel", "*.xlsx"), ("All", "*.*")])
        if not path:
            return
        try:
            wb = openpyxl.Workbook()
            ws = wb.active
            ws.title = "LBJ"
            headers = ["Seq", "Time", "Train", "Dir", "Speed", "KM", "Loco", "Route",
                       "GPS", "RSSI", "RIC"]
            ws.append(headers)
            for cell in ws[1]:
                cell.font = openpyxl.styles.Font(bold=True)
            # sanitize strings for openpyxl XML compliance
            def _clean(s):
                if not s:
                    return ''
                return ''.join(c for c in s if c.isprintable() or c in '\n\r\t')
            for r in self.records:
                ws.append([
                    r.get('seq', ''),
                    r.get('time', ''),
                    r.get('train_id', ''),
                    r.get('direction', ''),
                    r.get('speed', ''),
                    r.get('km_post', ''),
                    r.get('loco', ''),
                    _clean(r.get('route', '')),
                    r.get('gps', ''),
                    r.get('rssi', ''),
                    r.get('ric', ''),
                ])
            for col in ws.columns:
                max_len = 0
                col_letter = col[0].column_letter
                for cell in col:
                    try:
                        max_len = max(max_len, len(str(cell.value or '')))
                    except:
                        pass
                ws.column_dimensions[col_letter].width = min(max_len + 3, 40)
            wb.save(path)
            self._log(f"Exported {len(self.records)} rows to {path}")
        except Exception as e:
            messagebox.showerror("Export fail", str(e))


if __name__ == '__main__':
    if not HAS_SERIAL and not HAS_BLEAK:
        print("Install: pip install pyserial bleak")
        sys.exit(1)
    root = tk.Tk()
    UploaderGUI(root)
    root.mainloop()
