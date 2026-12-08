#!/usr/bin/env python3
"""Standalone Sony A7C QEMU Bug Hunter Desktop GUI (zero external deps)."""

import argparse
import base64
import json
import threading
import tkinter as tk
from tkinter import filedialog, messagebox, ttk
import urllib.error
import urllib.request


BG = "#0f1117"
PANEL = "#171b24"
CARD = "#1d222e"
BORDER = "#2b3242"
FG = "#e6edf3"
MUTED = "#8b949e"
ACCENT = "#4f8cff"
GREEN = "#2ea043"
AMBER = "#d29922"
RED = "#f85149"


class BugHunterApp(tk.Tk):
    def __init__(self, base_url: str):
        super().__init__()
        self.title("Sony A7C QEMU — Bug Hunter")
        self.geometry("1260x820")
        self.minsize(980, 660)
        self.configure(bg=BG)

        self.base_url = tk.StringVar(value=base_url.rstrip("/"))
        self.auto_poll = tk.BooleanVar(value=True)
        self.log_filter = tk.StringVar(value="")
        self.status_text = tk.StringVar(value="Connecting...")

        self._busy = False
        self._last_report = None
        self._prev_gpio = {}
        self._lcd_photo = None
        self._poll_job = None

        self._setup_style()
        self._build_ui()
        self.after(200, self.refresh_all)

    def _setup_style(self):
        style = ttk.Style(self)
        style.theme_use("clam")
        style.configure("TNotebook", background=PANEL, borderwidth=0)
        style.configure("TNotebook.Tab", background=CARD, foreground=MUTED, padding=(12, 6))
        style.map("TNotebook.Tab", background=[("selected", ACCENT)], foreground=[("selected", "#ffffff")])
        style.configure(
            "Dark.Treeview",
            background=CARD,
            foreground=FG,
            fieldbackground=CARD,
            borderwidth=0,
            rowheight=24,
            font=("Consolas", 9),
        )
        style.configure(
            "Dark.Treeview.Heading",
            background=PANEL,
            foreground=MUTED,
            relief="flat",
            font=("Segoe UI", 9, "bold"),
        )
        style.map("Dark.Treeview", background=[("selected", "#26334d")])

    def _build_ui(self):
        # Top toolbar
        top = tk.Frame(self, bg=PANEL, height=48, highlightthickness=1, highlightbackground=BORDER)
        top.pack(fill="x", padx=10, pady=(10, 6))

        tk.Label(top, text="A7C BUG HUNTER", bg=PANEL, fg=FG, font=("Segoe UI", 11, "bold")).pack(
            side="left", padx=(12, 14), pady=8
        )
        tk.Label(top, text="Panel URL:", bg=PANEL, fg=MUTED, font=("Segoe UI", 9)).pack(side="left")
        url_entry = tk.Entry(
            top, textvariable=self.base_url, width=28, bg=CARD, fg=FG, insertbackground=FG,
            relief="flat", font=("Consolas", 9), highlightthickness=1, highlightbackground=BORDER
        )
        url_entry.pack(side="left", padx=(6, 8), ipady=3)
        url_entry.bind("<Return>", lambda _e: self.refresh_all())

        self._btn(top, "Refresh", self.refresh_all, ACCENT).pack(side="left", padx=3)
        self._btn(top, "Test MENU Key", self.run_test_menu, "#334155").pack(side="left", padx=3)
        self._btn(top, "Export JSON", self.export_json, "#334155").pack(side="left", padx=3)

        tk.Checkbutton(
            top, text="Auto-poll (2s)", variable=self.auto_poll, command=self._schedule_poll,
            bg=PANEL, fg=FG, selectcolor=CARD, activebackground=PANEL, activeforeground=FG,
            font=("Segoe UI", 9)
        ).pack(side="left", padx=(10, 4))

        self.status_lbl = tk.Label(
            top, textvariable=self.status_text, bg=PANEL, fg=AMBER, font=("Consolas", 9, "bold")
        )
        self.status_lbl.pack(side="right", padx=12)

        # Main split paned window
        main = tk.PanedWindow(self, orient="horizontal", bg=BG, sashwidth=6, bd=0)
        main.pack(fill="both", expand=True, padx=10, pady=(0, 10))

        left = tk.Frame(main, bg=BG, width=420)
        right = tk.Frame(main, bg=BG)
        main.add(left, minsize=380)
        main.add(right, minsize=560)

        # Left: LCD Preview + Keypad + Health Checks
        lcd_card = tk.LabelFrame(
            left, text=" Live LCD ", bg=PANEL, fg=MUTED, font=("Segoe UI", 9, "bold"),
            bd=1, relief="solid", highlightthickness=0
        )
        lcd_card.pack(fill="x", pady=(0, 8))

        self.lcd_canvas = tk.Label(
            lcd_card, text="Waiting for LCD...", bg="#000000", fg=MUTED,
            width=48, height=13, font=("Consolas", 9)
        )
        self.lcd_canvas.pack(padx=8, pady=(6, 4))

        self.lcd_meta = tk.Label(lcd_card, text="state=—  hash=—", bg=PANEL, fg=MUTED, font=("Consolas", 8))
        self.lcd_meta.pack(anchor="w", padx=10, pady=(0, 6))

        # Quick Keypad
        pad = tk.Frame(lcd_card, bg=PANEL)
        pad.pack(fill="x", padx=8, pady=(0, 8))
        for label, key in (
            ("MENU", "m"), ("FN", "f"), ("UP", "up"), ("DOWN", "down"),
            ("LEFT", "left"), ("RIGHT", "right"), ("OK", "ret"),
        ):
            self._btn(pad, label, lambda k=key: self.send_key(k), "#283042", padx=7, pady=2).pack(
                side="left", padx=2
            )

        # Health Checks
        chk_card = tk.LabelFrame(
            left, text=" Automated Health Checks ", bg=PANEL, fg=MUTED, font=("Segoe UI", 9, "bold"),
            bd=1, relief="solid"
        )
        chk_card.pack(fill="both", expand=True)

        self.checks_tree = ttk.Treeview(
            chk_card, columns=("status", "check", "detail"), show="headings", style="Dark.Treeview"
        )
        self.checks_tree.heading("status", text="State")
        self.checks_tree.heading("check", text="Check")
        self.checks_tree.heading("detail", text="Detail")
        self.checks_tree.column("status", width=62, anchor="center", stretch=False)
        self.checks_tree.column("check", width=155, anchor="w", stretch=False)
        self.checks_tree.column("detail", width=180, anchor="w")
        self.checks_tree.tag_configure("pass", foreground="#3fb950")
        self.checks_tree.tag_configure("warn", foreground="#d29922")
        self.checks_tree.tag_configure("fail", foreground="#f85149")
        self.checks_tree.pack(fill="both", expand=True, padx=6, pady=6)

        # Right: GPIO + HW Registers + Filtered Logs
        gpio_card = tk.LabelFrame(
            right, text=" Live GPIO Inspector (diff highlighted) ", bg=PANEL, fg=MUTED,
            font=("Segoe UI", 9, "bold"), bd=1, relief="solid"
        )
        gpio_card.pack(fill="x", pady=(0, 8))

        self.gpio_tree = ttk.Treeview(
            gpio_card, columns=("port", "dir", "in", "out", "note"), show="headings",
            height=6, style="Dark.Treeview"
        )
        for col, title, w in (
            ("port", "Port", 60), ("dir", "DIR", 105), ("in", "IN", 105),
            ("out", "OUT", 105), ("note", "Role", 240),
        ):
            self.gpio_tree.heading(col, text=title)
            self.gpio_tree.column(col, width=w, anchor="w" if col == "note" else "center")
        self.gpio_tree.tag_configure("changed", background="#3b2f15", foreground="#ffd479")
        self.gpio_tree.pack(fill="x", padx=6, pady=6)

        hw_card = tk.LabelFrame(
            right, text=" VPH / IIF0 / Lens BL Registers ", bg=PANEL, fg=MUTED,
            font=("Segoe UI", 9, "bold"), bd=1, relief="solid"
        )
        hw_card.pack(fill="x", pady=(0, 8))

        self.hw_tree = ttk.Treeview(
            hw_card, columns=("reg", "val"), show="headings", height=6, style="Dark.Treeview"
        )
        self.hw_tree.heading("reg", text="Register / QOM Property")
        self.hw_tree.heading("val", text="Value")
        self.hw_tree.column("reg", width=260, anchor="w")
        self.hw_tree.column("val", width=340, anchor="w")
        self.hw_tree.pack(fill="x", padx=6, pady=6)

        # Logs with filter
        log_card = tk.LabelFrame(
            right, text=" Filtered Logs ", bg=PANEL, fg=MUTED, font=("Segoe UI", 9, "bold"),
            bd=1, relief="solid"
        )
        log_card.pack(fill="both", expand=True)

        fbar = tk.Frame(log_card, bg=PANEL)
        fbar.pack(fill="x", padx=6, pady=(4, 2))
        tk.Label(fbar, text="Filter:", bg=PANEL, fg=MUTED, font=("Segoe UI", 9)).pack(side="left")
        f_entry = tk.Entry(
            fbar, textvariable=self.log_filter, width=28, bg=CARD, fg=FG, insertbackground=FG,
            relief="flat", font=("Consolas", 9), highlightthickness=1, highlightbackground=BORDER
        )
        f_entry.pack(side="left", padx=6, ipady=2)
        f_entry.bind("<KeyRelease>", lambda _e: self._render_logs())
        self._btn(fbar, "Clear", lambda: (self.log_filter.set(""), self._render_logs()), "#283042", padx=6, pady=1).pack(side="left")

        nb = ttk.Notebook(log_card)
        nb.pack(fill="both", expand=True, padx=6, pady=(2, 6))

        self.console_txt = self._make_log_box(nb, "Console Log")
        self.qemu_txt = self._make_log_box(nb, "QEMU / CamPig Log")

    def _make_log_box(self, notebook, title):
        frame = tk.Frame(notebook, bg=CARD)
        txt = tk.Text(
            frame, bg=CARD, fg=FG, insertbackground=FG, relief="flat",
            font=("Consolas", 8.5), wrap="none", state="disabled"
        )
        ysb = tk.Scrollbar(frame, orient="vertical", command=txt.yview)
        txt.configure(yscrollcommand=ysb.set)
        ysb.pack(side="right", fill="y")
        txt.pack(side="left", fill="both", expand=True)
        notebook.add(frame, text=title)
        return txt

    def _btn(self, parent, text, cmd, bg, padx=10, pady=4):
        return tk.Button(
            parent, text=text, command=cmd, bg=bg, fg="#ffffff", activebackground=ACCENT,
            activeforeground="#ffffff", relief="flat", font=("Segoe UI", 9, "bold"),
            padx=padx, pady=pady, cursor="hand2"
        )

    def _http_get(self, path: str, timeout=3.0):
        req = urllib.request.Request(f"{self.base_url.get().rstrip('/')}{path}")
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return resp.read()

    def _http_post(self, path: str, payload: dict | None = None, timeout=10.0):
        data = json.dumps(payload or {}).encode() if payload is not None else b""
        req = urllib.request.Request(
            f"{self.base_url.get().rstrip('/')}{path}",
            data=data,
            headers={"Content-Type": "application/json", "X-A7C-Panel": "1"},
            method="POST",
        )
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return resp.read()

    def _schedule_poll(self):
        if self._poll_job is not None:
            self.after_cancel(self._poll_job)
            self._poll_job = None
        if self.auto_poll.get():
            self._poll_job = self.after(2000, self.refresh_all)

    def refresh_all(self):
        if self._busy:
            self._schedule_poll()
            return
        self._busy = True

        def worker():
            try:
                report = json.loads(self._http_get("/api/debug/report", timeout=4.0).decode())
                lcd_bytes = None
                if report.get("running"):
                    try:
                        lcd_bytes = self._http_get("/lcd.png", timeout=3.0)
                    except Exception:
                        lcd_bytes = None
                self.after(0, lambda: self._apply_report(report, lcd_bytes, None))
            except Exception as exc:
                self.after(0, lambda e=str(exc): self._apply_report(None, None, e))

        threading.Thread(target=worker, daemon=True).start()

    def _apply_report(self, report, lcd_bytes, err):
        self._busy = False
        if err or report is None:
            self.status_text.set(f"DISCONNECTED ({err})")
            self.status_lbl.configure(fg=RED)
            self._schedule_poll()
            return

        self._last_report = report
        running = report.get("running")
        state = report.get("state", "—")
        uptime = report.get("uptime", 0)
        self.status_text.set(f"{'RUNNING' if running else 'STOPPED'} • {state} • {uptime}s")
        self.status_lbl.configure(fg=GREEN if running else RED)

        self.lcd_meta.configure(
            text=f"state={report.get('lcd_state', '—')}   hash={report.get('lcd_hash') or '—'}"
        )
        if lcd_bytes:
            try:
                b64 = base64.b64encode(lcd_bytes).decode("ascii")
                img = tk.PhotoImage(data=b64)
                if img.width() > 420:
                    scale = max(1, img.width() // 360)
                    img = img.subsample(scale, scale)
                self._lcd_photo = img
                self.lcd_canvas.configure(image=img, text="", width=0, height=0)
            except Exception:
                pass

        # Health checks
        self.checks_tree.delete(*self.checks_tree.get_children())
        for chk in report.get("checks", []):
            st = chk.get("status", "warn")
            self.checks_tree.insert(
                "", "end", values=(st.upper(), chk.get("name", ""), chk.get("detail", "")), tags=(st,)
            )

        # GPIO table with diff highlighting
        self.gpio_tree.delete(*self.gpio_tree.get_children())
        for g in report.get("gpio", []):
            p = g["port"]
            vals = tuple(f"0x{g[k]:08x}" if g.get(k) is not None else "—" for k in ("dir", "in", "out"))
            changed = p in self._prev_gpio and self._prev_gpio[p] != vals
            self._prev_gpio[p] = vals
            tag = ("changed",) if changed else ()
            self.gpio_tree.insert("", "end", values=(f"P{p}", *vals, g.get("note", "")), tags=tag)

        # HW registers + lens BL
        self.hw_tree.delete(*self.hw_tree.get_children())
        for k, v in (report.get("hw") or {}).items():
            self.hw_tree.insert("", "end", values=(k, v))

        self._render_logs()
        self._schedule_poll()

    def _render_logs(self):
        if not self._last_report:
            return
        needle = self.log_filter.get().strip().lower()
        for widget, key in ((self.console_txt, "console_tail"), (self.qemu_txt, "qemu_tail")):
            lines = self._last_report.get(key) or []
            if needle:
                lines = [l for l in lines if needle in l.lower()]
            widget.configure(state="normal")
            widget.delete("1.0", "end")
            widget.insert("1.0", "\n".join(lines))
            widget.see("end")
            widget.configure(state="disabled")

    def send_key(self, key: str):
        def worker():
            try:
                self._http_post(f"/key/tap/{key}", None, timeout=4.0)
                self.after(600, self.refresh_all)
            except Exception as exc:
                self.after(0, lambda e=str(exc): self.status_text.set(f"Key error: {e}"))

        threading.Thread(target=worker, daemon=True).start()

    def run_test_menu(self):
        self.status_text.set("Testing MENU key (~5s)...")
        self.status_lbl.configure(fg=AMBER)

        def worker():
            try:
                res = json.loads(self._http_post("/api/debug/test_menu", None, timeout=12.0).decode())
                msg = (
                    f"MENU test: changed={res.get('changed')} "
                    f"({res.get('before_hash')} -> {res.get('after_hash')}, lcd={res.get('lcd_state')})"
                )
                self.after(0, lambda: (self.status_text.set(msg), self.refresh_all()))
            except Exception as exc:
                self.after(0, lambda e=str(exc): messagebox.showerror("Test MENU Key", e))

        threading.Thread(target=worker, daemon=True).start()

    def export_json(self):
        if not self._last_report:
            messagebox.showinfo("Export JSON", "No report loaded yet.")
            return
        path = filedialog.asksaveasfilename(
            title="Save Bug Hunter Report",
            defaultextension=".json",
            initialfile="a7c_debug_report.json",
            filetypes=[("JSON files", "*.json"), ("All files", "*.*")],
        )
        if not path:
            return
        with open(path, "w", encoding="utf-8") as f:
            json.dump(self._last_report, f, indent=2)
        self.status_text.set(f"Saved {path}")


def main():
    ap = argparse.ArgumentParser(description="Standalone Sony A7C QEMU Bug Hunter GUI")
    ap.add_argument("--url", default="http://127.0.0.1:8642", help="a7c_panel.py base URL")
    args = ap.parse_args()
    app = BugHunterApp(args.url)
    app.mainloop()


if __name__ == "__main__":
    main()
