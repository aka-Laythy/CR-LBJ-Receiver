#!/usr/bin/env python3
"""
LBJ log uploader - Flet GUI (cross-platform, Android-ready)
Dual mode: Serial / BLE. Export to XLSX.
"""

import sys, os, time, struct, threading, queue, asyncio, datetime, copy
import flet as ft

RECORD_SIZE = 114
BLE_TX_CHAR = "0000fff1-0000-1000-8000-00805f9b34fb"
BLE_RX_CHAR = "0000fff2-0000-1000-8000-00805f9b34fb"
APP_DIR = os.path.dirname(__file__)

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

HAS_XLSX = False
try:
    import openpyxl
    HAS_XLSX = True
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
    r['train_id'] = data[0x09:0x11].split(b'\x00')[0].decode('ascii', errors='ignore') if data[0x08] == 1 else ''
    if data[0x08] == 1:
        spd = struct.unpack_from('<h', data, 0x11)[0]
        r['speed'] = str(spd) if spd != 0xFFFF else ''
        r['km_post'] = data[0x13:0x17].split(b'\x00')[0].decode('ascii', errors='ignore')
        r['direction'] = {1: '下行', 3: '上行'}.get(data[0x17], '')
    else:
        r['speed'] = r['km_post'] = r['direction'] = ''
    if data[0x18] == 1:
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


class BleBackend:
    def __init__(self, address, rx_queue, log_cb=None):
        self.address = address
        self.client = None
        self.rx_queue = rx_queue
        self.log_cb = log_cb

    def _log(self, msg):
        if self.log_cb:
            self.log_cb(msg)

    async def connect(self):
        self.client = bleak.BleakClient(self.address, timeout=15)
        await self.client.connect()
        self._log(f"MTU={self.client.mtu_size}")
        await self.client.start_notify(BLE_TX_CHAR, self._notify_handler)
        return True

    async def disconnect(self):
        if self.client and self.client.is_connected:
            try:
                await self.client.stop_notify(BLE_TX_CHAR)
            except:
                pass
            await self.client.disconnect()

    async def write(self, data, raw=False):
        if self.client and self.client.is_connected:
            payload = data if raw else (data.encode() if isinstance(data, str) else data)
            self._log(f">> {payload[:40]}")
            await self.client.write_gatt_char(BLE_RX_CHAR, payload, response=True)

    def _notify_handler(self, sender, data):
        self.rx_queue.put(copy.copy(data))


def _ble_worker(address, cmd_queue, rx_queue, status_cb, log_cb):
    async def run():
        bk = BleBackend(address, rx_queue, log_cb)
        status_cb("connecting")
        try:
            await bk.connect()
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
                    await bk.write(cmd[6:])
                if cmd and cmd.startswith("write_raw:"):
                    await bk.write(bytes.fromhex(cmd[10:]), raw=True)
        finally:
            try:
                await bk.disconnect()
            except:
                pass
            status_cb("disconnected")

    asyncio.run(run())


class UploaderApp:
    def __init__(self, page: ft.Page):
        self.page = page
        page.title = "LBJ Uploader"
        page.theme_mode = ft.ThemeMode.DARK
        page.scroll = ft.ScrollMode.AUTO
        page.padding = 10
        page.spacing = 10

        self.records = []
        self.running = False
        self.ser = None
        self.ble_connected = False
        self.ble_cmd_queue = queue.Queue()
        self.ble_rx_queue = queue.Queue()
        self.ble_thread = None
        self.ble_rx_buf = bytearray()
        self.ble_rx_lock = threading.Lock()

        # serial controls
        self.mode_tabs = ft.Tabs(
            selected_index=1 if HAS_BLEAK else 0,
            on_change=self._on_tab_change,
            tabs=[
                ft.Tab(text="Serial", content=self._build_serial()),
                ft.Tab(text="BLE", content=self._build_ble()),
            ],
        )

        # action bar
        self.lbl_count = ft.Text("Records: ?", size=14)
        self.btn_read = ft.FilledButton("Read All", on_click=self._on_read, disabled=True)
        self.btn_export = ft.FilledButton("Export XLSX", on_click=self._on_export, disabled=True)

        # progress
        self.progress = ft.ProgressBar(value=0, visible=False)

        # log area
        self.log_list = ft.ListView(expand=True, spacing=2, auto_scroll=True)

        # layout
        page.add(
            self.mode_tabs,
            ft.Row([self.lbl_count, self.btn_read, self.btn_export], spacing=10),
            self.progress,
            ft.Container(
                content=self.log_list,
                border=ft.border.all(1, ft.Colors.OUTLINE),
                border_radius=6,
                padding=8,
                expand=True,
            ),
        )

        self._poll_ble_rx()

    # ─── helpers ────────────────────────────────────────
    def log(self, msg):
        ts = datetime.datetime.now().strftime('%H:%M:%S')
        self.log_list.controls.append(ft.Text(f"[{ts}] {msg}", size=12))
        # keep log manageable
        if len(self.log_list.controls) > 500:
            self.log_list.controls = self.log_list.controls[-300:]
        self.page.update()

    def ble_log(self, msg):
        self.log_list.controls.append(ft.Text(f"  {msg}", size=11, color=ft.Colors.GREY_400))
        self.page.update()

    # ─── serial tab ─────────────────────────────────────
    def _build_serial(self):
        self.ser_port = ft.Dropdown(width=300, label="Port")
        self.ser_btn = ft.FilledTonalButton("Connect", on_click=self._ser_toggle)
        self.ser_host = ft.TextField(label="Host (Android USB)", width=200,
                                      hint_text="192.168.x.x")
        return ft.Column([
            ft.Row([
                self.ser_port,
                ft.IconButton(icon=ft.Icons.REFRESH, on_click=self._ser_refresh),
                self.ser_btn,
            ], wrap=True),
        ])

    def _ser_refresh(self, e=None):
        if not HAS_SERIAL:
            self.log("Serial library not available")
            return
        ports = serial.tools.list_ports.comports()
        self.ser_port.options = [ft.dropdown.Option(p.device) for p in ports]
        if ports:
            self.ser_port.value = ports[0].device
        self.page.update()

    def _ser_toggle(self, e=None):
        if self.ser and self.ser.is_open:
            self._ser_disconnect()
        else:
            self._ser_connect()

    def _ser_connect(self):
        port = self.ser_port.value
        if not port:
            self.log("Select a port")
            return
        try:
            self.ser = serial.Serial(port, 921600, timeout=2)
            time.sleep(0.3)
            self.ser.reset_input_buffer()
            self.ser_btn.text = "Disconnect"
            self.btn_read.disabled = False
            self.log(f"Serial {port} 921600")
            self.page.update()
        except Exception as ex:
            self.log(f"Serial error: {ex}")

    def _ser_disconnect(self):
        if self.ser:
            try:
                self.ser.close()
            except:
                pass
            self.ser = None
        self.ser_btn.text = "Connect"
        self.btn_read.disabled = True
        self.page.update()

    # ─── BLE tab ────────────────────────────────────────
    def _build_ble(self):
        self.ble_addr = ft.TextField(label="Device address", width=200)
        self.ble_devices = ft.Dropdown(width=300, label="Scanned devices")
        self.ble_btn = ft.FilledTonalButton("Connect", on_click=self._ble_toggle)
        self.ble_scan_btn = ft.IconButton(icon=ft.Icons.BLUETOOTH_SEARCHING,
                                           on_click=self._ble_scan)
        self.ble_status = ft.Text("---", size=12, color=ft.Colors.GREY_500)

        def on_dev_sel(e):
            if self.ble_devices.value:
                self.ble_addr.value = self.ble_devices.value.split('  ')[0].strip()
                self.page.update()

        self.ble_devices.on_change = on_dev_sel
        return ft.Column([
            ft.Row([self.ble_addr, self.ble_scan_btn, self.ble_btn], wrap=True),
            ft.Row([self.ble_devices, self.ble_status], wrap=True),
        ])

    def _ble_scan(self, e=None):
        if not HAS_BLEAK:
            self.log("Bleak not installed")
            return
        self.log("Scanning BLE...")
        self.ble_devices.options = []
        self.page.update()

        def scan():
            async def _scan():
                scanner = bleak.BleakScanner()
                await scanner.start()
                await asyncio.sleep(4)
                await scanner.stop()
                return list(scanner.discovered_devices)
            devs = asyncio.run(_scan())
            self.page.after(0, lambda: self._scan_done(devs))

        threading.Thread(target=scan, daemon=True).start()

    def _scan_done(self, devs):
        nb = []
        other = []
        for d in devs:
            label = f"{d.address}  ({d.name or '?'})"
            (nb if (d.name and 'NB' in d.name.upper()) else other).append(label)
        items = nb + other
        self.ble_devices.options = [ft.dropdown.Option(x) for x in items]
        if nb:
            self.ble_devices.value = nb[0]
            self.ble_addr.value = nb[0].split('  ')[0].strip()
        elif items:
            self.ble_devices.value = items[0]
            self.ble_addr.value = items[0].split('  ')[0].strip()
        self.log(f"Found {len(items)} devices ({len(nb)} NB)")
        self.page.update()

    def _ble_toggle(self, e=None):
        if self.ble_connected:
            self._ble_disconnect()
        else:
            self._ble_connect()

    def _ble_connect(self):
        addr = self.ble_addr.value.strip()
        if not addr:
            self.log("Enter address or scan")
            return
        self.log(f"Connecting {addr}...")
        self.ble_btn.disabled = True
        self.page.update()

        self.ble_cmd_queue = queue.Queue()
        self.ble_rx_queue = queue.Queue()
        with self.ble_rx_lock:
            self.ble_rx_buf = bytearray()

        self.ble_thread = threading.Thread(
            target=_ble_worker,
            args=(addr, self.ble_cmd_queue, self.ble_rx_queue,
                  self._ble_status_cb, self.ble_log),
            daemon=True
        )
        self.ble_thread.start()

    def _ble_disconnect(self):
        if self.ble_thread and self.ble_thread.is_alive():
            self.ble_cmd_queue.put("disconnect")
            self.ble_thread = None
        else:
            self._ble_status("disconnected")

    def _ble_status_cb(self, status):
        self.page.after(0, lambda: self._ble_status(status))

    def _ble_status(self, status):
        if status == "connecting":
            self.ble_status.value = "Connecting..."
            self.ble_status.color = ft.Colors.BLUE_400
        elif status == "connected":
            self.ble_status.value = "Connected"
            self.ble_status.color = ft.Colors.GREEN_400
            self.ble_btn.text = "Disconnect"
            self.ble_btn.disabled = False
            self.ble_connected = True
            self.btn_read.disabled = False
            self.log("BLE connected")
        elif status.startswith("error"):
            self.ble_status.value = "Failed"
            self.ble_status.color = ft.Colors.RED_400
            self.ble_btn.text = "Connect"
            self.ble_btn.disabled = False
            self.ble_connected = False
            self.log(f"BLE error: {status[6:]}")
        elif status == "disconnected":
            self.ble_status.value = "---"
            self.ble_status.color = ft.Colors.GREY_500
            self.ble_btn.text = "Connect"
            self.ble_btn.disabled = False
            self.ble_connected = False
            self.btn_read.disabled = True
        self.page.update()

    def _on_tab_change(self, e=None):
        pass

    # ─── BLE rx polling ─────────────────────────────────
    def _poll_ble_rx(self):
        try:
            while True:
                data = self.ble_rx_queue.get_nowait()
                with self.ble_rx_lock:
                    self.ble_rx_buf.extend(data)
        except queue.Empty:
            pass
        self.page.after(50, self._poll_ble_rx)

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

    # ─── read all ────────────────────────────────────────
    def _on_read(self, e=None):
        if self.running:
            return
        self.running = True
        self.btn_read.disabled = True
        self.btn_export.disabled = True
        self.progress.visible = True
        self.progress.value = 0
        self.records.clear()
        self.log("Reading all records...")
        self.page.update()

        if self.ser and self.ser.is_open:
            threading.Thread(target=self._read_serial, daemon=True).start()
        elif self.ble_connected:
            threading.Thread(target=self._read_ble, daemon=True).start()
        else:
            self.log("No connection")
            self._read_done()

    def _read_serial(self):
        try:
            ser = self.ser
            ser.reset_input_buffer()
            ser.write(b"LBJ_READALL\n")
            line = ser.readline()
            if not line or not line.strip().decode(errors='ignore').startswith("[LBJ] CNT="):
                raise Exception("No CNT")
            total = int(line.strip().decode(errors='ignore').split('=')[1])
            self.log(f"Total: {total}")
            self._set_progress_max(total)
            rx = 0
            while rx < total:
                line = ser.readline()
                if not line:
                    continue
                text = line.strip().decode(errors='ignore')
                if text.startswith("[LBJ] DONE"):
                    break
                if not text.startswith("REC:"):
                    continue
                try:
                    raw = bytes.fromhex(text.split(':')[2])
                    r = parse_record(raw)
                    if r:
                        self.records.append(r)
                        rx += 1
                        self._update_progress(rx)
                except:
                    pass
            self.log(f"Got {len(self.records)} records")
        except Exception as ex:
            self.log(f"Error: {ex}")
        finally:
            self.page.after(0, self._read_done)

    def _read_ble(self):
        try:
            with self.ble_rx_lock:
                self.ble_rx_buf = bytearray()

            self.ble_cmd_queue.put("write:LBJ_READALL\n")
            self.ble_cmd_queue.put("write:\n")

            resp = self._pop_ble_line(timeout=10)
            if not resp or not resp.startswith("[LBJ] CNT="):
                raise Exception(f"No CNT: {resp}")
            total = int(resp.split('=')[1])
            self.log(f"Total: {total}")
            self._set_progress_max(total)

            rx = 0
            trigger_tick = time.monotonic()
            while rx < total:
                line = self._pop_ble_line(timeout=0.3)
                if line is None:
                    if time.monotonic() - trigger_tick > 0.1:
                        self.ble_cmd_queue.put("write:\n")
                        trigger_tick = time.monotonic()
                    continue
                if line.startswith("[LBJ] DONE"):
                    break
                if not line.startswith("REC:"):
                    continue
                try:
                    raw = bytes.fromhex(line.split(':')[2])
                    r = parse_record(raw)
                    if r:
                        self.records.append(r)
                        rx += 1
                        self._update_progress(rx)
                except:
                    pass
            self.log(f"Got {len(self.records)} records")
        except Exception as ex:
            self.log(f"Error: {ex}")
        finally:
            self.page.after(0, self._read_done)

    def _set_progress_max(self, total):
        self.page.after(0, lambda: setattr(self.progress, 'value', None))

    def _update_progress(self, rx):
        pass  # Flet ProgressBar with indeterminate mode; we show counts in log

    def _read_done(self):
        self.running = False
        self.btn_read.disabled = False
        self.progress.visible = False
        if self.records:
            self.btn_export.disabled = False
            for i, r in enumerate(self.records[:5]):
                self.log(f"  {r.get('time','?'):22s} | {r.get('speed','?'):>4s} km/h")
            if len(self.records) > 5:
                self.log(f"  ... and {len(self.records)-5} more")
        self.page.update()

    # ─── export XLSX ─────────────────────────────────────
    def _on_export(self, e=None):
        if not self.records:
            return
        if not HAS_XLSX:
            self.log("openpyxl not installed (pip install openpyxl)")
            return
        default_name = f"lbj_{datetime.date.today().isoformat()}.xlsx"
        path = os.path.join(os.path.expanduser("~"), "Downloads", default_name)
        self.log(f"Exporting to {path}...")
        self.page.update()
        threading.Thread(target=self._export_xlsx, args=(path,), daemon=True).start()

    def _export_xlsx(self, path):
        try:
            import openpyxl
            wb = openpyxl.Workbook()
            ws = wb.active
            ws.title = "LBJ"
            headers = ["Seq", "Time", "Train", "Dir", "Speed", "KM", "Loco", "Route",
                       "GPS", "RSSI", "RIC"]
            ws.append(headers)
            # style header
            for cell in ws[1]:
                cell.font = openpyxl.styles.Font(bold=True)
            for r in self.records:
                ws.append([
                    r.get('seq', ''),
                    r.get('time', ''),
                    r.get('train_id', ''),
                    r.get('direction', ''),
                    r.get('speed', ''),
                    r.get('km_post', ''),
                    r.get('loco', ''),
                    r.get('route', ''),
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
            self.page.after(0, lambda p=path: self.log(f"Saved {len(self.records)} rows to {p}"))
        except Exception as ex:
            self.page.after(0, lambda: self.log(f"Export error: {ex}"))


def main():
    ft.app(target=UploaderApp, assets_dir=APP_DIR)


if __name__ == '__main__':
    main()
