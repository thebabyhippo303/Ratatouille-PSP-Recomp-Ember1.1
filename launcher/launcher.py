#!/usr/bin/env python3
# Nimbus Recomp launcher for Disney-Pixar Ratatouille (ULUS10247).
# Original work for the Ember 1.1 timed bring-up, adapted from our UNI (ULUS10582) launcher. GPL-3.0-or-later.
import gi
gi.require_version('Gtk', '3.0')
gi.require_version('GdkPixbuf', '2.0')
from gi.repository import Gtk, Gdk, GdkPixbuf, GLib, Pango
import json, os, subprocess, threading, math
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parents[1]
WORK = ROOT / "work"
SETTINGS_PATH = WORK / "launcher-settings.json"
REPO_URL = "https://github.com/thebabyhippo303/Ratatouille-PSP-Recomp-Ember1.1"

DEFAULTS = {"iso": "", "scale": 1, "window": "960x544", "fullscreen": False, "hud": True, "sound": True, "gamepad": True, "volume": 100}
WINDOW_SIZES = ["960x544", "1280x720", "1440x816", "1728x972"]
SCALES = [(1, "480x272"), (2, "960x544"), (3, "1440x816"), (4, "1920x1088"), (6, "2880x1632"), (8, "3840x2176 4K")]

CSS = b"""
* { font-family: "DejaVu Sans", "Noto Sans", sans-serif; }
window, .root { background-color: #0b0d12; color: #e6ecf5; }
.card { background-color: #131823; border: 1px solid #242c3c; border-radius: 18px; }
.section-title { color: #ff9a55; font-size: 11px; font-weight: 700; letter-spacing: 2px; }
.card-title { color: #f8fafc; font-size: 22px; font-weight: 700; }
.muted { color: #8b97aa; font-size: 12px; }
.dim { color: #64708a; font-size: 11px; }
.status-key { color: #8b97aa; font-size: 12px; }
.status-val { color: #e6ecf5; font-size: 12px; font-weight: 600; }
.ok { color: #6ee7a0; }
.bad { color: #ff7b72; }
button.play {
  background-image: linear-gradient(135deg, #ff8a3d, #ff5f1f);
  color: #160b03; border: none; border-radius: 14px;
  font-size: 24px; font-weight: 800; letter-spacing: 2px;
  padding: 18px 24px; box-shadow: 0 6px 20px rgba(255, 122, 40, 0.25);
}
button.play:hover { background-image: linear-gradient(135deg, #ffa25e, #ff6f33); }
button.play:active { background-image: linear-gradient(135deg, #e87830, #e05318); }
button.ghost {
  background-color: #1a2130; color: #dbe4f0; border: 1px solid #2b3548;
  border-radius: 10px; padding: 9px 14px; font-size: 12px; font-weight: 600;
}
button.ghost:hover { background-color: #222b3e; border-color: #3a4760; }
button.seg {
  background-color: #1a2130; color: #b6c2d4; border: 1px solid #2b3548;
  border-radius: 10px; padding: 8px 0; font-size: 12px; font-weight: 700;
  box-shadow: none; text-shadow: none; -gtk-icon-shadow: none; min-width: 48px;
}
button.seg:hover { background-color: #222b3e; }
button.seg:checked {
  background-image: linear-gradient(135deg, #ff8a3d, #ff5f1f);
  color: #180b02; border-color: #ff8a3d;
}
combobox button {
  background-color: #1a2130; color: #dbe4f0; border: 1px solid #2b3548;
  border-radius: 10px; padding: 6px 12px; font-size: 12px;
}
combobox arrow { color: #8b97aa; }
switch { background-color: #232c3d; border-radius: 14px; }
switch:checked { background-color: #ff7a2e; }
switch slider { background-color: #f1f5f9; border-radius: 12px; }
textview, textview text { background-color: #0d1119; color: #cdd7e5; }
.settings-row { padding: 4px 0; }
.footer { color: #5f6b82; font-size: 11px; }
dialog { background-color: #131823; }
dialog .dialog-vbox { padding: 8px; }
"""


def load_settings():
    WORK.mkdir(parents=True, exist_ok=True)
    data = dict(DEFAULTS)
    try:
        if SETTINGS_PATH.exists():
            data.update(json.loads(SETTINGS_PATH.read_text()))
    except Exception:
        pass
    return data


def save_settings(s):
    WORK.mkdir(parents=True, exist_ok=True)
    SETTINGS_PATH.write_text(json.dumps(s, indent=2) + "\n")


def find_host():
    for p in (ROOT / "build" / "ratatouille_host", ROOT / "work" / "host" / "ratatouille_host"):
        if p.is_file() and os.access(p, os.X_OK):
            return p
    return None


def find_iso(settings):
    cand = settings.get("iso") or os.environ.get("ISO", "")
    if cand and Path(cand).is_file():
        return Path(cand)
    for p in sorted(ROOT.glob("*.iso")):
        return p
    for p in sorted((ROOT / "iso_files").glob("*.iso")):
        return p
    return None


def setup_status(settings):
    host = find_host()
    iso = find_iso(settings)
    elf = ROOT / "lift" / "media" / "relocated.elf"
    lifted = ROOT / "lift" / "source" / "lifted.o"
    eop_cands = [Path(os.environ.get("EOP_DIR", "")) / "build" / "renderer" / "base" / "native" / "sagas" / "libsagas_live_graphics.so",
                 Path.home() / "eye-of-providence-public" / "build" / "renderer" / "base" / "native" / "sagas" / "libsagas_live_graphics.so",
                 Path.home() / "eye-of-providence-release" / "linux" / "lib" / "libsagas_live_graphics.so"]
    eop = next((c for c in eop_cands if c.is_file()), eop_cands[0])
    return {
        "host": host,
        "iso": iso,
        "core": bool(elf.is_file() and lifted.is_file()),
        "install": bool(elf.is_file() and lifted.is_file()),
        "renderer": eop.is_file(),
    }


class Launcher(Gtk.Window):
    def __init__(self):
        super().__init__(title="Disney-Pixar Ratatouille — Nimbus Recomp")
        self.settings = load_settings()
        self.proc = None
        self.set_default_size(1080, 700)
        self.set_size_request(1080, 700)
        self.set_resizable(False)
        self.set_position(Gtk.WindowPosition.CENTER)
        self.set_icon(self.make_icon())

        provider = Gtk.CssProvider()
        provider.load_from_data(CSS)
        Gtk.StyleContext.add_provider_for_screen(Gdk.Screen.get_default(), provider, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)
        Gtk.Settings.get_default().set_property("gtk-application-prefer-dark-theme", True)

        root = Gtk.Box(orientation=Gtk.Orientation.VERTICAL)
        root.get_style_context().add_class("root")
        self.add(root)

        banner_png = self.make_banner()
        banner = Gtk.Image.new_from_file(str(banner_png))
        banner.set_size_request(1080, 218)
        root.pack_start(banner, False, False, 0)

        body = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=18)
        body.set_margin_start(22); body.set_margin_end(22); body.set_margin_top(16); body.set_margin_bottom(8)
        root.pack_start(body, True, True, 0)

        body.pack_start(self.build_play_card(), False, False, 0)
        body.pack_start(self.build_settings_card(), True, True, 0)

        footer = Gtk.Label()
        footer.set_markup('<span>GPL-3.0  ·  Nimbus Lifter Kit 07  +  hashi-lib  +  Eye of Providence v0.1  ·  Pre-release, timed bring-up  ·  Ember 1.1</span>')
        footer.get_style_context().add_class("footer")
        footer.set_margin_top(2); footer.set_margin_bottom(10)
        root.pack_start(footer, False, False, 0)

        self.refresh_status()

    def make_icon(self):
        WORK.mkdir(parents=True, exist_ok=True)
        path = WORK / "launcher-icon.png"
        img = Image.new("RGBA", (64, 64), (14, 17, 24, 255))
        d = ImageDraw.Draw(img, "RGBA")
        pts = []
        for i in range(160):
            t = i / 160.0; th = t * 3.6 * 2 * math.pi; r = 3 + t * 24
            pts.append((32 + r * math.cos(th), 32 + r * math.sin(th)))
        d.line(pts, fill=(255, 132, 48, 255), width=5, joint="curve")
        img.save(path)
        return GdkPixbuf.Pixbuf.new_from_file(str(path))

    # ---------------- banner ----------------
    @staticmethod
    def _font(path, size):
        try:
            return ImageFont.truetype(path, size)
        except Exception:
            return ImageFont.load_default()

    @staticmethod
    def _spaced(d, x, y, txt, font, fill, spacing=0):
        for ch in txt:
            d.text((x, y), ch, font=font, fill=fill)
            x += d.textlength(ch, font=font) + spacing
        return x

    def make_banner(self):
        WORK.mkdir(parents=True, exist_ok=True)
        path = WORK / "launcher-banner.png"
        W, H = 1080, 218
        # diagonal gradient background
        base = Image.new("RGB", (W, H))
        px = base.load()
        for y in range(H):
            for x in range(W):
                t = (x / W * 0.65 + y / H * 0.35)
                r = int(11 + (33 - 11) * t); g = int(14 + (25 - 14) * t); b = int(20 + (28 - 20) * t)
                px[x, y] = (r, g, b)
        img = base.convert("RGBA")

        # warm radial glow behind vortex
        glow = Image.new("RGBA", (W, H), (0, 0, 0, 0))
        gd = ImageDraw.Draw(glow)
        cx, cy = W - 170, H // 2
        for rad, alpha in ((190, 16), (150, 22), (110, 30), (70, 42), (38, 55)):
            gd.ellipse((cx - rad, cy - rad, cx + rad, cy + rad), fill=(255, 120, 35, alpha))
        img = Image.alpha_composite(img, glow)

        # three-arm vortex spiral
        spiral = Image.new("RGBA", (W, H), (0, 0, 0, 0))
        sd = ImageDraw.Draw(spiral)
        for arm in range(3):
            for width, alpha in ((14, 38), (8, 92), (3, 215)):
                pts = []
                for i in range(190):
                    t = i / 190.0
                    th = t * 2.15 * 2 * math.pi + arm * 2 * math.pi / 3
                    r = 10 + t * 112
                    pts.append((cx + r * math.cos(th), cy + r * math.sin(th)))
                col = (255, 146, 54, alpha) if width > 3 else (255, 178, 86, alpha)
                sd.line(pts, fill=col, width=width, joint="curve")
        sd.ellipse((cx - 7, cy - 7, cx + 7, cy + 7), fill=(255, 190, 105, 245))
        img = Image.alpha_composite(img, spiral)

        # faint scan bars on the bottom edge
        bars = Image.new("RGBA", (W, H), (0, 0, 0, 0))
        bd = ImageDraw.Draw(bars)
        for x in range(0, W, 6):
            bd.rectangle((x, H - 16, x + 2, H), fill=(255, 140, 50, 12))
        img = Image.alpha_composite(img, bars)

        d = ImageDraw.Draw(img)
        f_label = self._font("/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", 11)
        f_series = self._font("/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf", 18)
        f_title = self._font("/usr/share/fonts/truetype/liberation/LiberationSansNarrow-Bold.ttf", 66)
        # shrink title if it would collide with the vortex
        title = "RATATOUILLE"
        while d.textlength(title, font=f_title) > 760 and f_title.size > 30:
            f_title = self._font("/usr/share/fonts/truetype/liberation/LiberationSansNarrow-Bold.ttf", f_title.size - 2)
        self._spaced(d, 34, 22, "NIMBUS RECOMP", f_label, (255, 160, 82, 245), spacing=4)
        self._spaced(d, 34, 40, "DISNEY · PIXAR", f_series, (210, 224, 244, 245), spacing=2)
        d.text((32, 56), title, font=f_title, fill=(250, 252, 255, 255))
        self._spaced(d, 34, 148, "LINUX STATIC RECOMP  ·  PSP  ·  ULUS10247  ·  ONE PLAYER", f_label, (160, 175, 202, 240), spacing=1)

        # pills top-right
        def pill(x, y, label, bg, fg):
            tw = d.textlength(label, font=f_label)
            bw, bh = int(tw + 22), 26
            d.rounded_rectangle((x, y, x + bw, y + bh), radius=13, fill=bg)
            d.text((x + 11, y + 6), label, font=f_label, fill=fg)
            return bw
        bw1 = pill(W - 230, 22, "PRE-RELEASE", (42, 28, 18, 235), (255, 176, 104, 255))
        pill(W - 230 + bw1 + 10, 22, "KIT 07", (24, 29, 42, 235), (198, 214, 244, 255))

        d.rectangle((0, H - 2, W, H), fill=(255, 138, 60, 170))
        img.convert("RGB").save(path)
        return path

    # ---------------- cards ----------------
    def build_play_card(self):
        card = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=12)
        card.get_style_context().add_class("card")
        card.set_size_request(360, -1)
        card.set_margin_start(0)

        inner = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=12)
        inner.set_margin_start(20); inner.set_margin_end(20); inner.set_margin_top(18); inner.set_margin_bottom(18)
        card.pack_start(inner, True, True, 0)

        t = Gtk.Label(label="PLAY"); t.set_halign(Gtk.Align.START); t.get_style_context().add_class("section-title")
        inner.pack_start(t, False, False, 0)
        title = Gtk.Label(label="Ready to play"); title.set_halign(Gtk.Align.START); title.get_style_context().add_class("card-title")
        inner.pack_start(title, False, False, 0)
        sub = Gtk.Label(label="Boots straight into the port with your settings below.")
        sub.set_line_wrap(True); sub.set_halign(Gtk.Align.START); sub.get_style_context().add_class("muted")
        inner.pack_start(sub, False, False, 0)

        self.play_btn = Gtk.Button(label="▶   PLAY")
        self.play_btn.get_style_context().add_class("play")
        self.play_btn.connect("clicked", self.on_play)
        inner.pack_start(self.play_btn, False, False, 4)

        self.run_label = Gtk.Label(label="")
        self.run_label.set_halign(Gtk.Align.START); self.run_label.get_style_context().add_class("dim")
        inner.pack_start(self.run_label, False, False, 0)

        self.cover = Gtk.Image()
        self.cover.set_halign(Gtk.Align.CENTER)
        self._cover_for = None
        inner.pack_start(self.cover, False, False, 4)

        sep = Gtk.Separator(orientation=Gtk.Orientation.HORIZONTAL)
        inner.pack_start(sep, False, False, 4)

        self.status_rows = {}
        grid = Gtk.Grid(column_spacing=12, row_spacing=9)
        for i, key in enumerate(("Core", "ISO", "Boot image", "Renderer")):
            k = Gtk.Label(label=key); k.set_halign(Gtk.Align.START); k.get_style_context().add_class("status-key")
            v = Gtk.Label(label="…"); v.set_halign(Gtk.Align.START); v.set_ellipsize(Pango.EllipsizeMode.MIDDLE)
            v.set_max_width_chars(26); v.get_style_context().add_class("status-val")
            grid.attach(k, 0, i, 1, 1); grid.attach(v, 1, i, 1, 1)
            self.status_rows[key] = v
        inner.pack_start(grid, False, False, 0)

        btn_row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        choose = Gtk.Button(label="Choose ISO…"); choose.get_style_context().add_class("ghost")
        choose.connect("clicked", self.on_choose_iso)
        build = Gtk.Button(label="Build core…"); build.get_style_context().add_class("ghost")
        build.connect("clicked", self.on_build_core)
        btn_row.pack_start(choose, True, True, 0); btn_row.pack_start(build, True, True, 0)
        inner.pack_start(btn_row, False, False, 0)

        return card

    def build_settings_card(self):
        card = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=12)
        card.get_style_context().add_class("card")
        inner = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=12)
        inner.set_margin_start(22); inner.set_margin_end(22); inner.set_margin_top(18); inner.set_margin_bottom(18)
        card.pack_start(inner, True, True, 0)

        t = Gtk.Label(label="SETTINGS"); t.set_halign(Gtk.Align.START); t.get_style_context().add_class("section-title")
        inner.pack_start(t, False, False, 0)
        title = Gtk.Label(label="Display & options"); title.set_halign(Gtk.Align.START); title.get_style_context().add_class("card-title")
        inner.pack_start(title, False, False, 0)

        # internal resolution
        row = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=6); row.get_style_context().add_class("settings-row")
        lbl = Gtk.Label(label="Internal resolution"); lbl.set_halign(Gtk.Align.START); lbl.get_style_context().add_class("status-val")
        row.pack_start(lbl, False, False, 0)
        segs = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        self.scale_buttons = {}
        for val, sub in SCALES:
            b = Gtk.ToggleButton(label="4K" if val == 8 else f"{val}x")
            b.set_relief(Gtk.ReliefStyle.NONE)
            b.get_style_context().add_class("seg")
            b.connect("clicked", self.on_scale, val)
            self.scale_buttons[val] = b
            segs.pack_start(b, True, True, 0)
        row.pack_start(segs, False, False, 0)
        sub = Gtk.Label(label="1x 480×272 · 2x 960×544 · 3x 1440×816 · 4x 1920×1088 · 6x 2880×1632 · 4K 3840×2176")
        sub.set_halign(Gtk.Align.START); sub.get_style_context().add_class("dim")
        row.pack_start(sub, False, False, 0)
        inner.pack_start(row, False, False, 0)

        # window size
        row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=10); row.get_style_context().add_class("settings-row")
        lbl = Gtk.Label(label="Window size"); lbl.set_halign(Gtk.Align.START); lbl.set_hexpand(True); lbl.get_style_context().add_class("status-val")
        row.pack_start(lbl, True, True, 0)
        self.window_combo = Gtk.ComboBoxText()
        for ws in WINDOW_SIZES:
            self.window_combo.append(ws, ws.replace("x", " × "))
        self.window_combo.set_active_id(self.settings.get("window", "960x544") if self.settings.get("window") in WINDOW_SIZES else "960x544")
        self.window_combo.connect("changed", self.on_window_changed)
        row.pack_start(self.window_combo, False, False, 0)
        inner.pack_start(row, False, False, 0)

        # switches
        for key, label, sublabel in (("fullscreen", "Fullscreen at launch", "F11 toggles it in game too"),
                                     ("hud", "Performance HUD", "FPS, frame/emu time, resolution  (F1 in game)"),
                                     ("sound", "Sound", "ALSA output  (M in game toggles mute)"),
                                     ("gamepad", "Gamepad", "SDL3 controller when present")):
            row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=10); row.get_style_context().add_class("settings-row")
            col = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=2); col.set_hexpand(True)
            lbl = Gtk.Label(label=label); lbl.set_halign(Gtk.Align.START); lbl.get_style_context().add_class("status-val")
            sl = Gtk.Label(label=sublabel); sl.set_halign(Gtk.Align.START); sl.get_style_context().add_class("dim")
            col.pack_start(lbl, False, False, 0); col.pack_start(sl, False, False, 0)
            sw = Gtk.Switch(); sw.set_valign(Gtk.Align.CENTER)
            sw.set_active(bool(self.settings.get(key, key in ("hud", "sound", "gamepad"))))
            sw.connect("state-set", self.on_switch, key)
            setattr(self, f"{key}_switch", sw)
            row.pack_start(col, True, True, 0); row.pack_end(sw, False, False, 0)
            inner.pack_start(row, False, False, 0)

        vrow = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=10); vrow.get_style_context().add_class("settings-row")
        vcol = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=2); vcol.set_hexpand(True)
        vlbl = Gtk.Label(label="Volume"); vlbl.set_halign(Gtk.Align.START); vlbl.get_style_context().add_class("status-val")
        vsub = Gtk.Label(label="Starting gain  ( [ ] in game)"); vsub.set_halign(Gtk.Align.START); vsub.get_style_context().add_class("dim")
        vcol.pack_start(vlbl, False, False, 0); vcol.pack_start(vsub, False, False, 0)
        self.gain = Gtk.Scale.new_with_range(Gtk.Orientation.HORIZONTAL, 0, 100, 5)
        self.gain.set_size_request(180, -1)
        self.gain.set_value(int(self.settings.get("volume", 100)))
        self.gain.connect("value-changed", self.on_volume)
        vrow.pack_start(vcol, True, True, 0); vrow.pack_start(self.gain, False, False, 0)
        inner.pack_start(vrow, False, False, 0)

        sep = Gtk.Separator(orientation=Gtk.Orientation.HORIZONTAL)
        inner.pack_start(sep, False, False, 4)

        hrow = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        for label, cb in (("Controls", self.on_controls), ("About & provenance", self.on_about), ("GitHub", self.on_repo)):
            b = Gtk.Button(label=label); b.get_style_context().add_class("ghost")
            b.connect("clicked", cb)
            hrow.pack_start(b, True, True, 0)
        inner.pack_start(hrow, False, False, 0)

        # sync widgets with saved settings
        self._updating_scale = True
        self.update_scale_buttons()
        self._updating_scale = False
        return card

    # ---------------- actions ----------------
    def update_scale_buttons(self):
        cur = int(self.settings.get("scale", 1))
        for val, b in self.scale_buttons.items():
            b.set_active(val == cur)

    def on_scale(self, button, val):
        if getattr(self, "_updating_scale", False):
            return
        self.settings["scale"] = int(val)
        self._updating_scale = True
        self.update_scale_buttons()
        self._updating_scale = False
        save_settings(self.settings)

    def on_window_changed(self, combo):
        ws = combo.get_active_id()
        if ws:
            self.settings["window"] = ws
            save_settings(self.settings)

    def on_switch(self, switch, state, key):
        self.settings[key] = bool(state)
        save_settings(self.settings)
        return False

    def on_volume(self, scale):
        self.settings["volume"] = int(round(scale.get_value()))
        save_settings(self.settings)

    def _refresh_cover(self, iso):
        try:
            key = str(iso) if iso else ""
            if key == self._cover_for:
                return
            self._cover_for = key
            if not iso:
                self.cover.clear(); return
            cache = WORK / "cover-cache"
            cache.mkdir(parents=True, exist_ok=True)
            import hashlib as _hl
            png = cache / ("icon-" + _hl.sha256(key.encode()).hexdigest()[:12] + ".png")
            if not png.is_file():
                tmpdir = cache / "tmp7z"
                tmpdir.mkdir(exist_ok=True)
                r = subprocess.run(["7z", "x", "-y", "-o" + str(tmpdir), str(iso),
                                    "PSP_GAME/ICON0.PNG"], capture_output=True, timeout=60)
                src = tmpdir / "PSP_GAME" / "ICON0.PNG"
                if r.returncode == 0 and src.is_file():
                    png.write_bytes(src.read_bytes())
            if png.is_file():
                pix = GdkPixbuf.Pixbuf.new_from_file_at_size(str(png), 320, 182)
                self.cover.set_from_pixbuf(pix)
            else:
                self.cover.clear()
        except Exception:
            pass

    def refresh_status(self):
        st = setup_status(self.settings)
        self.status = st
        def setv(key, text, cls=None):
            lbl = self.status_rows[key]
            lbl.set_text(text)
            ctx = lbl.get_style_context()
            for c in ("ok", "bad"): ctx.remove_class(c)
            if cls: ctx.add_class(cls)
        setv("Core", "Ready" if st["core"] else "Missing — Build core", "ok" if st["core"] else "bad")
        iso = st["iso"]
        setv("ISO", iso.name if iso else "Not selected", "ok" if iso else "bad")
        self._refresh_cover(iso)
        setv("Boot image", "Ready" if st["install"] else "Missing — Build core", "ok" if st["install"] else "bad")
        setv("Renderer", "Eye of Providence" if st["renderer"] else "Missing", "ok" if st["renderer"] else "bad")
        if not self.proc:
            if st["host"] and st["iso"] and st["core"] and st["install"]:
                self.play_btn.set_sensitive(True)
                self.run_label.set_text("All inputs ready")
            else:
                self.play_btn.set_sensitive(False)
                self.run_label.set_text("Choose an ISO and run Build core first")

    def on_choose_iso(self, _btn):
        dlg = Gtk.FileChooserDialog(title="Select your Ratatouille ISO", parent=self,
                                    action=Gtk.FileChooserAction.OPEN)
        dlg.add_buttons("Cancel", Gtk.ResponseType.CANCEL, "Select", Gtk.ResponseType.ACCEPT)
        f = Gtk.FileFilter(); f.set_name("PSP disc images (*.iso, *.cso)")
        for pat in ("*.iso", "*.ISO", "*.cso", "*.CSO"): f.add_pattern(pat)
        dlg.add_filter(f)
        cur = self.settings.get("iso")
        if cur and Path(cur).parent.is_dir():
            dlg.set_current_folder(str(Path(cur).parent))
        if dlg.run() == Gtk.ResponseType.ACCEPT:
            path = dlg.get_filename()
            self.settings["iso"] = path
            save_settings(self.settings)
        dlg.destroy()
        self.refresh_status()

    def log_dialog(self, title):
        dlg = Gtk.Dialog(title=title, parent=self, modal=False)
        dlg.set_default_size(760, 460)
        box = dlg.get_content_area()
        box.set_spacing(8); box.set_border_width(10)
        sw = Gtk.ScrolledWindow(); sw.set_hexpand(True); sw.set_vexpand(True)
        tv = Gtk.TextView(); tv.set_editable(False); tv.set_monospace(True); tv.set_wrap_mode(Gtk.WrapMode.WORD_CHAR)
        sw.add(tv); box.pack_start(sw, True, True, 0)
        close = dlg.add_button("Close", Gtk.ResponseType.CLOSE)
        close.connect("clicked", lambda *_: dlg.hide())
        dlg.show_all()
        return dlg, tv

    def on_build_core(self, _btn):
        iso = find_iso(self.settings)
        if not iso:
            self.on_choose_iso(None)
            iso = find_iso(self.settings)
        if not iso:
            return
        dlg, tv = self.log_dialog("Building core from your ISO")
        buf = tv.get_buffer()

        def append(text):
            buf.insert(buf.get_end_iter(), text)
            tv.scroll_to_mark(buf.get_insert(), 0.0, False, 0, 0)
        append(f"$ scripts/build_all.sh {iso}\n\n")

        def worker():
            try:
                p = subprocess.Popen(["bash", str(ROOT / "scripts" / "build_all.sh"), str(iso)],
                                     cwd=str(ROOT), stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                     text=True, bufsize=1)
                for line in p.stdout:
                    GLib.idle_add(append, line)
                rc = p.wait()
                GLib.idle_add(append, f"\n[finished with exit code {rc}]\n")
            except Exception as e:
                GLib.idle_add(append, f"\n[error: {e}]\n")
            GLib.idle_add(self.refresh_status)
        threading.Thread(target=worker, daemon=True).start()

    def on_controls(self, _btn):
        dlg = Gtk.Dialog(title="Controls", parent=self, modal=True)
        dlg.add_button("Close", Gtk.ResponseType.CLOSE)
        box = dlg.get_content_area(); box.set_spacing(10); box.set_border_width(18)
        head = Gtk.Label(); head.set_markup("<b>Game pad (PSP)</b>"); head.set_halign(Gtk.Align.START)
        box.pack_start(head, False, False, 0)
        grid = Gtk.Grid(column_spacing=36, row_spacing=6)
        rows = [("D-pad", "Arrow keys"), ("Analog stick", "I J K L or gamepad"),
                ("Cross (confirm / jump)", "Z or Space"),
                ("Circle", "X"), ("Square", "A"), ("Triangle", "S"),
                ("Start", "Enter"), ("Select", "BackSpace"), ("L / R", "Q / E"), ("Quit", "Escape")]
        for i, (a, b) in enumerate(rows):
            l = Gtk.Label(label=a); l.set_halign(Gtk.Align.START); r = Gtk.Label(label=b); r.set_halign(Gtk.Align.START)
            grid.attach(l, 0, i, 1, 1); grid.attach(r, 1, i, 1, 1)
        box.pack_start(grid, False, False, 0)
        head2 = Gtk.Label(); head2.set_markup("<b>Host</b>"); head2.set_halign(Gtk.Align.START)
        head2.set_margin_top(8); box.pack_start(head2, False, False, 0)
        grid2 = Gtk.Grid(column_spacing=36, row_spacing=6)
        rows2 = [("Performance HUD", "F1"), ("Internal resolution 1x–4K", "F2"),
                 ("Fullscreen", "F11 or Alt+Enter"), ("Pause / resume", "P"),
                 ("Mute / volume", "M / [ / ]")]
        for i, (a, b) in enumerate(rows2):
            l = Gtk.Label(label=a); l.set_halign(Gtk.Align.START); r = Gtk.Label(label=b); r.set_halign(Gtk.Align.START)
            grid2.attach(l, 0, i, 1, 1); grid2.attach(r, 1, i, 1, 1)
        box.pack_start(grid2, False, False, 0)
        dlg.show_all(); dlg.run(); dlg.destroy()

    def on_about(self, _btn):
        dlg = Gtk.Dialog(title="About & provenance", parent=self, modal=True)
        dlg.add_button("Close", Gtk.ResponseType.CLOSE)
        dlg.set_default_size(620, 420)
        box = dlg.get_content_area(); box.set_spacing(10); box.set_border_width(18)
        txt = (
            "<b>Disney-Pixar Ratatouille — Nimbus Recomp</b>\n"
            "Linux static recomp test port for PSP (ULUS10247), one player only.\n\n"
            "<b>Built with</b>\n"
            "• Nimbus Lifter Kit 07 — translates the game's own decrypted executable to C\n"
            "• hashi-lib — PSP disc and memory-stick I/O\n"
            "• Eye of Providence v0.1 — shared renderer and PSP GE decoder\n"
            "• Original GPL-3.0 host runtime and launcher (Ember 1.1, adapted from our UNI port)\n\n"
            "<b>No game code or assets are included</b> — the scripts build the lifted core and "
            "from your own ISO (plain BOOT.BIN — no PGD/INSDIR decryption needed).\n\n"
            "Host controls: F1 HUD · F2 internal resolution · F11 fullscreen · P pause · M mute.\n\n"
            "License: GPL-3.0-or-later for our contributions. See PROVENANCE.md in the repository."
        )
        lbl = Gtk.Label(); lbl.set_markup(txt); lbl.set_line_wrap(True); lbl.set_max_width_chars(62)
        lbl.set_halign(Gtk.Align.START); lbl.set_valign(Gtk.Align.START); lbl.set_selectable(True)
        box.pack_start(lbl, True, True, 0)
        link = Gtk.LinkButton(uri=REPO_URL, label="github.com/thebabyhippo303/Ratatouille-PSP-Recomp-Ember1.1")
        link.set_halign(Gtk.Align.START)
        box.pack_start(link, False, False, 0)
        dlg.show_all(); dlg.run(); dlg.destroy()

    def on_repo(self, _btn):
        Gtk.show_uri_on_window(self, REPO_URL, Gdk.CURRENT_TIME)

    def on_play(self, _btn):
        self.settings["iso"] = str(self.status["iso"]) if self.status.get("iso") else self.settings.get("iso", "")
        save_settings(self.settings)
        st = setup_status(self.settings)
        if not (st["host"] and st["iso"] and st["core"] and st["install"]):
            self.refresh_status()
            return
        args = [str(st["host"]),
                "--elf", str(ROOT / "lift" / "media" / "relocated.elf"),
                "--iso", str(st["iso"]),
                "--memstick", str(WORK / "memstick"),
                "--log", str(WORK / "run.log"),
                "--timeout", "7200",
                "--scale", str(self.settings.get("scale", 1)),
                "--window", self.settings.get("window", "960x544")]
        if self.settings.get("fullscreen"): args.append("--fullscreen")
        if not self.settings.get("hud", True): args.append("--no-hud")
        if not self.settings.get("sound", True): args.append("--no-audio")
        if not self.settings.get("gamepad", True): args.append("--no-gamepad")
        args += ["--volume", str(int(self.settings.get("volume", 100)))]
        WORK.mkdir(parents=True, exist_ok=True)
        out = open(WORK / "host-stdout.log", "wb")
        try:
            self.proc = subprocess.Popen(args, cwd=str(ROOT), stdout=out, stderr=subprocess.STDOUT)
        except Exception as e:
            self.run_label.set_text(f"Could not launch: {e}")
            return
        self.play_btn.set_sensitive(False)
        self.run_label.set_text(f"Game running (pid {self.proc.pid})…")
        self.iconify()
        GLib.timeout_add(500, self.poll_proc)

    def poll_proc(self):
        if self.proc and self.proc.poll() is not None:
            self.proc = None
            self.deiconify()
            self.play_btn.set_sensitive(True)
            self.run_label.set_text("Game exited")
            self.refresh_status()
            return False
        return True


def main():
    app = Launcher()
    app.connect("destroy", Gtk.main_quit)
    app.show_all()
    Gtk.main()


if __name__ == "__main__":
    main()
