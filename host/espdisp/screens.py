"""Мониторы и окна: перечисление, поиск окна по заголовку, текущий прямоугольник захвата.

Все координаты — физические пиксели виртуального рабочего стола (как у DXGI и mss).
Мониторы нумеруются с 1 в порядке mss (`--list` показывает список); 0 у mss — весь стол, не используем.
Окна: Windows — Win32 через ctypes; macOS — Quartz CGWindowList (pyobjc, координаты в точках, как у mss;
на Mac не проверено). «hwnd» на macOS — номер окна CGWindowID.
"""

import ctypes
import sys
import time
from ctypes import wintypes

_dpi_done = False


def set_dpi_aware():
    """Координаты окон и захвата в физических пикселях. Вызывать до создания окон/захвата."""
    global _dpi_done
    if _dpi_done or sys.platform != "win32":
        return
    _dpi_done = True
    try:
        ctypes.windll.shcore.SetProcessDpiAwareness(2)  # per-monitor
    except OSError:
        pass  # уже задано (например, mss) — не страшно


def list_monitors():
    """[(номер, {left, top, width, height, is_primary}), ...] — номера с 1."""
    import mss

    set_dpi_aware()
    with mss.MSS() as s:
        return [(i, m) for i, m in enumerate(s.monitors) if i > 0]


def primary_monitor():
    mons = list_monitors()
    for i, m in mons:
        if m.get("is_primary"):
            return i
    return mons[0][0]


def monitor_at(x, y):
    """Номер монитора, содержащего точку; ближайший — если точка вне всех."""
    best, best_d = None, None
    for i, m in list_monitors():
        dx = max(m["left"] - x, 0, x - (m["left"] + m["width"] - 1))
        dy = max(m["top"] - y, 0, y - (m["top"] + m["height"] - 1))
        d = dx * dx + dy * dy
        if best_d is None or d < best_d:
            best, best_d = i, d
    return best


# ---------- окна (Windows) ----------

if sys.platform == "win32":
    _u32 = ctypes.WinDLL("user32", use_last_error=True)
    _dwm = ctypes.WinDLL("dwmapi")
    _k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    _HWND = wintypes.HWND
    _ENUMPROC = ctypes.WINFUNCTYPE(wintypes.BOOL, _HWND, wintypes.LPARAM)
    for _name, _args, _res in [
        ("EnumWindows", [_ENUMPROC, wintypes.LPARAM], wintypes.BOOL),
        ("IsWindow", [_HWND], wintypes.BOOL),
        ("IsWindowVisible", [_HWND], wintypes.BOOL),
        ("IsIconic", [_HWND], wintypes.BOOL),
        ("GetWindowTextLengthW", [_HWND], ctypes.c_int),
        ("GetWindowTextW", [_HWND, wintypes.LPWSTR, ctypes.c_int], ctypes.c_int),
        ("GetWindowLongW", [_HWND, ctypes.c_int], ctypes.c_long),
        ("GetClientRect", [_HWND, ctypes.POINTER(wintypes.RECT)], wintypes.BOOL),
        ("ClientToScreen", [_HWND, ctypes.POINTER(wintypes.POINT)], wintypes.BOOL),
        ("GetWindowThreadProcessId", [_HWND, ctypes.POINTER(wintypes.DWORD)], wintypes.DWORD),
    ]:
        _f = getattr(_u32, _name)
        _f.argtypes, _f.restype = _args, _res
    _dwm.DwmGetWindowAttribute.argtypes = [_HWND, wintypes.DWORD, ctypes.c_void_p, wintypes.DWORD]
    _dwm.DwmGetWindowAttribute.restype = ctypes.c_long
    _k32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    _k32.OpenProcess.restype = wintypes.HANDLE
    _k32.QueryFullProcessImageNameW.argtypes = [wintypes.HANDLE, wintypes.DWORD, wintypes.LPWSTR,
                                                ctypes.POINTER(wintypes.DWORD)]
    _k32.CloseHandle.argtypes = [wintypes.HANDLE]

_DWMWA_EXTENDED_FRAME_BOUNDS = 9
_DWMWA_CLOAKED = 14
_GWL_EXSTYLE = -20
_WS_EX_TOOLWINDOW = 0x80


def _title(hwnd):
    n = _u32.GetWindowTextLengthW(hwnd)
    buf = ctypes.create_unicode_buffer(n + 1)
    _u32.GetWindowTextW(hwnd, buf, n + 1)
    return buf.value


def _process_name(hwnd):
    pid = wintypes.DWORD()
    _u32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
    h = _k32.OpenProcess(0x1000, False, pid.value)  # PROCESS_QUERY_LIMITED_INFORMATION
    if not h:
        return "?"
    try:
        buf = ctypes.create_unicode_buffer(1024)
        n = wintypes.DWORD(len(buf))
        if _k32.QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(n)):
            return buf.value.rsplit("\\", 1)[-1]
        return "?"
    finally:
        _k32.CloseHandle(h)


def _cloaked(hwnd):
    # «Скрытые» окна UWP и окна других виртуальных рабочих столов видимы для IsWindowVisible
    v = ctypes.c_int(0)
    _dwm.DwmGetWindowAttribute(hwnd, _DWMWA_CLOAKED, ctypes.byref(v), ctypes.sizeof(v))
    return v.value != 0


def _list_windows_win():
    set_dpi_aware()
    out = []

    def cb(hwnd, _):
        if (_u32.IsWindowVisible(hwnd) and _u32.GetWindowTextLengthW(hwnd) > 0
                and not _u32.GetWindowLongW(hwnd, _GWL_EXSTYLE) & _WS_EX_TOOLWINDOW and not _cloaked(hwnd)):
            out.append((hwnd, _title(hwnd), _process_name(hwnd)))
        return True

    _u32.EnumWindows(_ENUMPROC(cb), 0)
    return out


def _mac_info(option, wid=0):
    import Quartz  # pyobjc-framework-Quartz

    return Quartz.CGWindowListCopyWindowInfo(option, wid) or []


def _list_windows_mac():
    import Quartz

    out = []
    for w in _mac_info(Quartz.kCGWindowListOptionOnScreenOnly | Quartz.kCGWindowListExcludeDesktopElements):
        if w.get("kCGWindowLayer", 0) != 0:  # меню, док, панели — не окна приложений
            continue
        owner = str(w.get("kCGWindowOwnerName", ""))
        # без разрешения «Запись экрана» заголовки пустые — остаётся имя приложения
        out.append((int(w["kCGWindowNumber"]), str(w.get("kCGWindowName") or owner), owner))
    return out


def list_windows():
    """[(hwnd, заголовок, процесс)] видимых окон верхнего уровня, сверху вниз по Z-порядку."""
    if sys.platform == "win32":
        return _list_windows_win()
    if sys.platform == "darwin":
        return _list_windows_mac()
    raise NotImplementedError("выбор окна есть только на Windows и macOS")


def window_exists(hwnd):
    if sys.platform == "win32":
        return bool(_u32.IsWindow(hwnd))
    import Quartz

    return bool(_mac_info(Quartz.kCGWindowListOptionIncludingWindow, hwnd))


def window_title(hwnd):
    if sys.platform == "win32":
        return _title(hwnd)
    import Quartz

    info = _mac_info(Quartz.kCGWindowListOptionIncludingWindow, hwnd)
    return str(info[0].get("kCGWindowName") or info[0].get("kCGWindowOwnerName", "")) if info else ""


def find_window(spec):
    """spec — подстрока заголовка или имени процесса (без учёта регистра) либо hwnd вида 0x1A2B.
    При нескольких совпадениях — верхнее по Z-порядку. None — не найдено."""
    if spec.lower().startswith("0x"):
        hwnd = int(spec, 16)
        return hwnd if window_exists(hwnd) else None
    s = spec.lower()
    for hwnd, title, proc in list_windows():
        if s in title.lower() or s == proc.lower() or s + ".exe" == proc.lower():
            return hwnd
    return None


def _window_rect_mac(wid):
    import Quartz

    info = _mac_info(Quartz.kCGWindowListOptionIncludingWindow, wid)
    if not info or not info[0].get("kCGWindowIsOnscreen"):  # закрыто или свёрнуто в Dock
        return None
    b = info[0]["kCGWindowBounds"]
    return int(b["X"]), int(b["Y"]), int(b["Width"]), int(b["Height"])


def window_rect(hwnd, client=True):
    """(left, top, width, height) окна; client=True — только клиентская область (без рамки и заголовка).
    None — окно закрыто или свёрнуто. На macOS — всегда с заголовком (client не различается)."""
    if sys.platform == "darwin":
        return _window_rect_mac(hwnd)
    if not _u32.IsWindow(hwnd) or _u32.IsIconic(hwnd):
        return None
    if client:
        r = wintypes.RECT()
        p = wintypes.POINT(0, 0)
        if not (_u32.GetClientRect(hwnd, ctypes.byref(r)) and _u32.ClientToScreen(hwnd, ctypes.byref(p))):
            return None
        return p.x, p.y, r.right - r.left, r.bottom - r.top
    # Без тени DWM (GetWindowRect включает невидимую рамку ~7 px)
    r = wintypes.RECT()
    if _dwm.DwmGetWindowAttribute(hwnd, _DWMWA_EXTENDED_FRAME_BOUNDS, ctypes.byref(r), ctypes.sizeof(r)):
        return None
    return r.left, r.top, r.right - r.left, r.bottom - r.top


class Target:
    """Что захватывать: монитор целиком, область монитора, окно (или область внутри окна),
    либо абсолютный прямоугольник. current() — (номер монитора, (left, top, w, h)) в координатах стола;
    прямоугольник окна перечитывается не чаще refresh секунд (окно можно двигать и менять размер)."""

    def __init__(self, monitor=None, region=None, window=None, client=True, rect=None, refresh=0.2, log=print):
        set_dpi_aware()
        self.region, self.client, self.refresh, self.log = region, client, refresh, log
        self.window_spec = window
        self.hwnd = None
        self.static = window is None  # прямоугольник не меняется — можно захватывать только его
        self._t = 0.0
        self._cur = None
        if window is not None:
            self._find(first=True)
        elif rect is not None:
            self._cur = (monitor_at(rect[0] + rect[2] // 2, rect[1] + rect[3] // 2), tuple(rect))
        else:
            mons = dict(list_monitors())
            mi = monitor if monitor is not None else primary_monitor()
            if mi not in mons:
                raise ValueError(f"нет монитора {mi}; есть: {', '.join(map(str, mons))} (см. --list)")
            m = mons[mi]
            r = (m["left"], m["top"], m["width"], m["height"])
            if region:
                r = _sub(r, region)
            self._cur = (mi, r)

    def _find(self, first=False):
        hwnd = find_window(self.window_spec)
        if hwnd != self.hwnd:
            if hwnd:
                self.log(f"[capture] окно 0x{hwnd:X}: «{window_title(hwnd)}»")
            elif first:
                raise ValueError(f"окно «{self.window_spec}» не найдено (см. --list)")
            else:
                self.log(f"[capture] окно «{self.window_spec}» закрыто — жду, пока появится снова")
            self.hwnd = hwnd

    def current(self):
        if self.static:
            return self._cur
        now = time.monotonic()
        if now - self._t >= self.refresh or self._cur is None:
            self._t = now
            r = window_rect(self.hwnd, self.client) if self.hwnd else None
            if r is None and (not self.hwnd or not window_exists(self.hwnd)):
                self._find()  # окно закрыли — ищем заново (например, перезапуск плеера)
                r = window_rect(self.hwnd, self.client) if self.hwnd else None
            if r is None or r[2] <= 0 or r[3] <= 0:
                self._cur = None  # свёрнуто/нет окна: источник держит последний кадр
            else:
                try:
                    if self.region:
                        r = _sub(r, self.region)
                    self._cur = (monitor_at(r[0] + r[2] // 2, r[1] + r[3] // 2), r)
                except ValueError:
                    self._cur = None  # окно уменьшили так, что область вне его
        return self._cur

    def describe(self):
        c = self.current()
        what = f"окно «{window_title(self.hwnd)}»" if self.hwnd else "область"
        return f"{what}: монитор {c[0]}, {c[1][2]}x{c[1][3]} @ {c[1][0]},{c[1][1]}" if c else f"{what}: нет"


def _sub(outer, region):
    """Область (x, y, w, h) относительно outer, обрезанная по его границам."""
    ox, oy, ow, oh = outer
    x, y, w, h = region
    x, y = max(0, x), max(0, y)
    w, h = min(w, ow - x), min(h, oh - y)
    if w <= 0 or h <= 0:
        raise ValueError(f"область {region} вне {ow}x{oh}")
    return ox + x, oy + y, w, h
