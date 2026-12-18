"""A minimal pure-Python Wayland client, for tests.

It reads protocol XML files, so any protocol can be used without generated
code:

    conn = Connection(protocol_files())
    shm = conn.bind("wl_shm")
    lock = conn.bind("ext_session_lock_manager_v1").lock()
    lock.on("locked", lambda: print("locked"))
    conn.roundtrip()

Requests are methods on objects (arguments in XML order; a new_id argument
is not passed, the new object is returned). Events are recorded in
obj.events and can also get a handler with obj.on(name, fn).
"""
import glob
import mmap
import os
import select
import socket
import struct
import time
import xml.etree.ElementTree as ET

HERE = os.path.dirname(os.path.abspath(__file__))


def protocol_files():
    wp = "/usr/share/wayland-protocols"
    files = ["/usr/share/wayland/wayland.xml"]
    files += glob.glob(os.path.join(HERE, "..", "protocols", "*.xml"))
    for rel in ["stable/xdg-shell/xdg-shell.xml",
                "staging/ext-session-lock/ext-session-lock-v1.xml",
                "staging/ext-idle-notify/ext-idle-notify-v1.xml",
                "staging/ext-foreign-toplevel-list/ext-foreign-toplevel-list-v1.xml",
                "staging/ext-workspace/ext-workspace-v1.xml",
                "staging/fractional-scale/fractional-scale-v1.xml",
                "unstable/relative-pointer/relative-pointer-unstable-v1.xml",
                "unstable/pointer-constraints/pointer-constraints-unstable-v1.xml",
                "unstable/keyboard-shortcuts-inhibit/"
                "keyboard-shortcuts-inhibit-unstable-v1.xml",
                "unstable/idle-inhibit/idle-inhibit-unstable-v1.xml",
                "unstable/xdg-decoration/xdg-decoration-unstable-v1.xml"]:
        files.append(os.path.join(wp, rel))
    return files


class Arg:
    def __init__(self, el):
        self.name = el.get("name")
        self.type = el.get("type")
        self.interface = el.get("interface")


class Message:
    def __init__(self, el):
        self.name = el.get("name")
        self.destructor = el.get("type") == "destructor"
        self.args = [Arg(a) for a in el.findall("arg")]


class Interface:
    def __init__(self, el):
        self.name = el.get("name")
        self.version = int(el.get("version"))
        self.requests = [Message(m) for m in el.findall("request")]
        self.events = [Message(m) for m in el.findall("event")]


def load_interfaces(paths):
    ifaces = {}
    for p in paths:
        for el in ET.parse(p).getroot().findall("interface"):
            ifaces[el.get("name")] = Interface(el)
    return ifaces


class ProtocolError(Exception):
    pass


class WlObject:
    def __init__(self, conn, oid, iface, version):
        self.conn = conn
        self.id = oid
        self.iface = iface
        self.version = version
        self.handlers = {}
        self.events = []

    def __repr__(self):
        return f"<{self.iface.name}@{self.id}>"

    def on(self, event, fn):
        self.handlers[event] = fn
        return self

    def all(self, event):
        return [args for name, args in self.events if name == event]

    def last(self, event):
        found = self.all(event)
        return found[-1] if found else None

    def __getattr__(self, name):
        if name.startswith("_"):
            raise AttributeError(name)
        for opcode, msg in enumerate(self.iface.requests):
            if msg.name == name:
                return lambda *a: self.conn._request(self, opcode, msg, list(a))
        raise AttributeError(f"{self.iface.name} has no request {name}")


def _pad(n):
    return (4 - n % 4) % 4


class Connection:
    def __init__(self, protocol_paths, display=None, runtime_dir=None):
        self.ifaces = load_interfaces(protocol_paths)
        display = display or os.environ.get("WAYLAND_DISPLAY", "wayland-0")
        runtime_dir = runtime_dir or os.environ["XDG_RUNTIME_DIR"]
        path = display if display.startswith("/") else os.path.join(runtime_dir, display)
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.connect(path)
        self.objects = {}
        self.next_id = 1
        self.inbuf = b""
        self.infds = []
        self.display = self._new_object(self.ifaces["wl_display"], 1)
        self.display.on("error", self._on_error)
        self.display.on("delete_id", lambda oid: self.objects.pop(oid, None))
        self.globals = {}
        self.registry = self.display.get_registry()
        self.registry.on("global", self._on_global)
        self.roundtrip()

    # ---- objects and globals

    def _on_global(self, name, interface, version):
        self.globals[interface] = (name, version)

    def _on_error(self, obj, code, message):
        raise ProtocolError(f"{obj}: error {code}: {message}")

    def _new_object(self, iface, version, oid=None):
        if oid is None:
            oid = self.next_id
            self.next_id += 1
        obj = WlObject(self, oid, iface, version)
        self.objects[oid] = obj
        return obj

    def has(self, interface):
        return interface in self.globals

    def bind(self, interface, version=None):
        if interface not in self.globals:
            raise KeyError(f"compositor does not offer {interface}")
        name, server_version = self.globals[interface]
        v = min(server_version, self.ifaces[interface].version, version or 1 << 30)
        return self.registry.bind(name, (interface, v))

    def bind_all(self, interface, version=None):
        """Every global of this interface (e.g. each wl_output)."""
        out = []
        for oname, (iname, ver) in list(self._all_globals()):
            if iname == interface:
                v = min(ver, self.ifaces[interface].version, version or 1 << 30)
                out.append(self.registry.bind(oname, (interface, v)))
        return out

    def _all_globals(self):
        for args in self.registry.all("global"):
            yield args["name"], (args["interface"], args["version"])

    # ---- wire format

    def _request(self, obj, opcode, msg, args):
        payload = b""
        fds = []
        new_obj = None
        for a in msg.args:
            if a.type == "new_id":
                if a.interface:
                    new_obj = self._new_object(self.ifaces[a.interface], obj.version)
                else:  # wl_registry.bind: (interface, version) tuple
                    iname, ver = args.pop(0)
                    b = iname.encode() + b"\0"
                    payload += struct.pack("<I", len(b)) + b + b"\0" * _pad(len(b))
                    payload += struct.pack("<I", ver)
                    new_obj = self._new_object(self.ifaces[iname], ver)
                payload += struct.pack("<I", new_obj.id)
                continue
            v = args.pop(0)
            if a.type == "int":
                payload += struct.pack("<i", v)
            elif a.type == "uint":
                payload += struct.pack("<I", v)
            elif a.type == "fixed":
                payload += struct.pack("<i", int(round(v * 256)))
            elif a.type == "string":
                if v is None:
                    payload += struct.pack("<I", 0)
                else:
                    b = v.encode() + b"\0"
                    payload += struct.pack("<I", len(b)) + b + b"\0" * _pad(len(b))
            elif a.type == "object":
                payload += struct.pack("<I", v.id if v else 0)
            elif a.type == "array":
                payload += struct.pack("<I", len(v)) + v + b"\0" * _pad(len(v))
            elif a.type == "fd":
                fds.append(v)
        if args:
            raise TypeError(f"{obj}.{msg.name}: too many arguments")
        data = struct.pack("<II", obj.id, ((8 + len(payload)) << 16) | opcode) + payload
        if fds:
            socket.send_fds(self.sock, [data], fds)
        else:
            self.sock.sendall(data)
        return new_obj

    def _unmarshal(self, obj, msg, body):
        off = 0
        out = {}
        for a in msg.args:
            t = a.type
            if t in ("int", "fixed"):
                v = struct.unpack_from("<i", body, off)[0]
                v = v / 256 if t == "fixed" else v
                off += 4
            elif t == "uint":
                v = struct.unpack_from("<I", body, off)[0]
                off += 4
            elif t in ("string", "array"):
                n = struct.unpack_from("<I", body, off)[0]
                off += 4
                raw = body[off:off + n]
                off += n + _pad(n)
                v = (raw[:-1].decode(errors="replace") if n else None) if t == "string" else raw
            elif t == "object":
                v = self.objects.get(struct.unpack_from("<I", body, off)[0])
                off += 4
            elif t == "new_id":
                oid = struct.unpack_from("<I", body, off)[0]
                off += 4
                v = self._new_object(self.ifaces[a.interface], obj.version, oid)
            elif t == "fd":
                v = self.infds.pop(0)
            out[a.name] = v
        return out

    def dispatch(self, timeout=0.0):
        """Reads and handles events. Returns False if nothing arrived."""
        r, _, _ = select.select([self.sock], [], [], timeout)
        if not r:
            return False
        data, fds, _, _ = socket.recv_fds(self.sock, 1 << 16, 64)
        if not data:
            raise ConnectionError("compositor closed the connection")
        self.inbuf += data
        self.infds += fds
        while len(self.inbuf) >= 8:
            oid, sizeop = struct.unpack_from("<II", self.inbuf)
            size = sizeop >> 16
            if len(self.inbuf) < size:
                break
            body = self.inbuf[8:size]
            self.inbuf = self.inbuf[size:]
            obj = self.objects.get(oid)
            if obj is None:
                continue
            msg = obj.iface.events[sizeop & 0xffff]
            args = self._unmarshal(obj, msg, body)
            obj.events.append((msg.name, args))
            fn = obj.handlers.get(msg.name)
            if fn:
                fn(*args.values())
        return True

    def pump(self, duration=0.05):
        end = time.time() + duration
        while True:
            left = end - time.time()
            if left <= 0:
                while self.dispatch(0):
                    pass
                return
            self.dispatch(left)

    def wait_for(self, cond, timeout=5.0, what="condition"):
        end = time.time() + timeout
        while not cond():
            left = end - time.time()
            if left <= 0:
                raise TimeoutError(f"timed out waiting for {what}")
            self.dispatch(min(left, 0.05))

    def roundtrip(self, timeout=5.0):
        cb = self.display.sync()
        done = []
        cb.on("done", lambda data: done.append(1))
        self.wait_for(lambda: done, timeout, "roundtrip")

    def close(self):
        self.sock.close()


# ------------------------------------------------------------------ helpers

def shm_buffer(conn, shm, w, h, color, patch=None):
    """A w x h XRGB buffer filled with 0xRRGGBB, with an optional
    (x, y, w, h, color) rectangle painted on top."""
    stride = w * 4
    size = stride * h
    fd = os.memfd_create("wl-test")
    os.ftruncate(fd, size)
    with mmap.mmap(fd, size) as m:
        m.write(struct.pack("<I", 0xff000000 | color) * (w * h))
        if patch:
            px, py, pw, ph, pc = patch
            row = struct.pack("<I", 0xff000000 | pc) * pw
            for y in range(py, py + ph):
                m.seek((y * w + px) * 4)
                m.write(row)
    pool = shm.create_pool(fd, size)
    os.close(fd)
    buf = pool.create_buffer(0, w, h, stride, 1)  # 1 = XRGB8888
    pool.destroy()
    return buf


class Window:
    """An xdg-shell toplevel filled with one colour."""

    def __init__(self, conn, title, w, h, color, decorations=False, follow_size=False):
        """follow_size: draw a new buffer at whatever size the compositor
        asks for (maximized, fullscreen)."""
        self.conn = conn
        self.follow_size = follow_size
        self.patch = None
        self.w, self.h, self.color = w, h, color
        self.compositor = conn.bind("wl_compositor", 6)
        self.shm = conn.bind("wl_shm", 1)
        self.wm_base = conn.bind("xdg_wm_base", 2)
        self.wm_base.on("ping", lambda serial: self.wm_base.pong(serial))
        # wl_surface.enter only names outputs this client has bound
        self.outputs = conn.bind_all("wl_output", 4)
        self.surface = self.compositor.create_surface()
        self.xdg = self.wm_base.get_xdg_surface(self.surface)
        self.toplevel = self.xdg.get_toplevel()
        self.toplevel.set_title(title)
        self.configured = False
        self.destroyed = False
        self.xdg.on("configure", self._configure)
        self.decoration = None
        if decorations:
            mgr = conn.bind("zxdg_decoration_manager_v1", 1)
            self.decoration = mgr.get_toplevel_decoration(self.toplevel)
        self.surface.commit()
        conn.wait_for(lambda: self.configured, what=f"{title} configure")

    def _configure(self, serial):
        if self.destroyed:
            return  # an event that crossed our destroy request
        self.xdg.ack_configure(serial)
        cfg = self.toplevel.last("configure")
        resize = (self.follow_size and cfg and cfg["width"] > 0 and cfg["height"] > 0
                  and (cfg["width"], cfg["height"]) != (self.w, self.h))
        if resize:
            self.w, self.h = cfg["width"], cfg["height"]
            self.patch = None
        if not self.configured or resize:
            self.surface.attach(shm_buffer(self.conn, self.shm, self.w, self.h,
                                           self.color, self.patch), 0, 0)
            self.surface.damage_buffer(0, 0, self.w, self.h)
        self.surface.commit()
        self.configured = True

    def paint(self, color, x, y, w, h):
        """Draws a rectangle in a new buffer (the previous one is gone from
        it) and damages only those two parts."""
        old = self.patch
        self.patch = (x, y, w, h, color)
        self.surface.attach(shm_buffer(self.conn, self.shm, self.w, self.h,
                                       self.color, self.patch), 0, 0)
        self.surface.damage_buffer(x, y, w, h)
        if old:
            self.surface.damage_buffer(*old[:4])
        self.surface.commit()
        self.conn.roundtrip()

    def destroy(self):
        self.destroyed = True
        if self.decoration:
            self.decoration.destroy()
        self.toplevel.destroy()
        self.xdg.destroy()
        self.surface.destroy()
