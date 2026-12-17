"""Assembles the ActionScript 2 that adds Options > Recomp Settings to the game's Options movie.

runtime/kernel/option_menu.cpp inserts the result as a DoAction in sprite 88 (the rows) after
the frame script that defines MovFocus_* and SelectButton_Push. What it does, as AS2:

    but_sub.duplicateMovieClip("but_rcs", 200);            // label, from the Subtitles row
    but_rcs._x = but_sub._x + DX; but_rcs._y = but_sub._y + DY;
    but_rcs.onEnterFrame = function () {                    // the copy's own frame script
        var t = this.getInstanceAtDepth(-16383).str;         // sets the Subtitles text again
        if (t.text != LABEL) t.text = LABEL;
    };
    hit_sub.duplicateMovieClip("hit_rcs", 201); hit_rcs._y = HIT_Y;   // CLIK focus grid
    hit_sub_1.duplicateMovieClip("hit_rcs_1", 202); hit_rcs_1._y = HIT_Y;
    hit_sub_2.duplicateMovieClip("hit_rcs_2", 203); hit_rcs_2._y = HIT_Y;
    def_vol._y += SHIFT; ok_vol._y += SHIFT; can_vol._y += SHIFT;      // room for the row
    function MovFocus_Recomp() { mSelectCursor = 10; but_rcs.gotoAndPlay("focus");
                                 flash.external.ExternalInterface.call("PlayMenuSoundCue", 5); }
    function MovUnFocus_Recomp() { but_rcs.gotoAndPlay("def"); }
    function Focus_Recomp_Out() { hit_rcs.focused = true; }   // left/right stay on the row
    hit_rcs.addEventListener("focusIn", this, "MovFocus_Recomp");
    hit_rcs.addEventListener("focusOut", this, "MovUnFocus_Recomp");
    hit_rcs_1.addEventListener("focusIn", this, "Focus_Recomp_Out");
    hit_rcs_2.addEventListener("focusIn", this, "Focus_Recomp_Out");
    rcs_push = SelectButton_Push;
    SelectButton_Push = function () {
        if (mSelectCursor == 10) { if (!bPush) flash.external.ExternalInterface.call("PlayMenuSoundCue", OPEN_CUE); }
        else rcs_push();
    };

Usage: python tools/option_menu_as.py [--bin out.bin]   (writes runtime/kernel/option_menu_script.inc)
"""
from __future__ import annotations

import argparse
import struct
from pathlib import Path

LABEL = "Recomp Settings"
OPEN_CUE = 24301      # option_menu.h kOpenCue
CURSOR = 10           # mSelectCursor of the new row (the game uses 0-9)
DX, DY = -3.3, 52.0   # label offset from the Subtitles label (rows lean left going down)
HIT_Y = 136.0         # focus grid: Subtitles 70, Default/OK/Cancel 203
LABEL_DEPTH = -16383  # the label clip, timeline depth 1 (Flash stores depth - 16384)
SHIFT = 14.0          # Default/OK/Cancel labels move down to make room


class Asm:
    def __init__(self):
        self.code = bytearray()

    def op(self, code: int, payload: bytes = b""):
        self.code.append(code)
        if code >= 0x80:
            self.code += struct.pack("<H", len(payload)) + payload

    def push(self, *values):
        payload = bytearray()
        for v in values:
            if isinstance(v, bool):
                payload += bytes([5, int(v)])
            elif isinstance(v, int):
                payload += bytes([7]) + struct.pack("<i", v)
            elif isinstance(v, float):
                payload += bytes([6]) + struct.pack("<II", *reversed(struct.unpack("<II", struct.pack("<d", v))))
            elif v is None:
                payload += bytes([2])
            elif isinstance(v, Reg):
                payload += bytes([4, v.n])
            else:
                payload += bytes([0]) + v.encode("latin1") + b"\0"
        self.op(0x96, bytes(payload))

    # Helpers in terms of the stack machine.
    def get(self, name):
        self.push(name); self.op(0x1C)  # GetVariable

    def set_var(self, name, emit_value):
        self.push(name); emit_value(); self.op(0x1D)  # SetVariable

    def member(self, obj, prop):
        self.get(obj); self.push(prop); self.op(0x4E)  # GetMember

    def set_member(self, obj, prop, emit_value):
        self.get(obj); self.push(prop); emit_value(); self.op(0x4F)  # SetMember

    def call_method(self, obj_emit, method, args, pop=True):
        # args pushed last-first, then count, object, method name.
        for a in reversed(args):
            a() if callable(a) else self.push(a)
        self.push(len(args)); obj_emit(); self.push(method); self.op(0x52)
        if pop: self.op(0x17)

    def external_call(self, *args):
        def obj():
            self.get("flash"); self.push("external"); self.op(0x4E); self.push("ExternalInterface"); self.op(0x4E)
        self.call_method(obj, "call", list(args))

    def function(self, name, body_emit, params=()):
        inner = Asm(); body_emit(inner)
        header = name.encode() + b"\0" + struct.pack("<H", len(params))
        for p in params: header += p.encode() + b"\0"
        header += struct.pack("<H", len(inner.code))
        self.op(0x9B, header)
        self.code += inner.code

    def if_jump(self):  # returns patch position (If with placeholder)
        self.op(0x9D, b"\0\0"); return len(self.code)

    def jump(self):
        self.op(0x99, b"\0\0"); return len(self.code)

    def land(self, at):  # branch target = here
        struct.pack_into("<h", self.code, at - 2, len(self.code) - at)


class Reg:
    def __init__(self, n): self.n = n


def build() -> bytes:
    a = Asm()
    # Label row.
    a.call_method(lambda: a.get("but_sub"), "duplicateMovieClip", ["but_rcs", 200])
    for prop, delta in (("_x", DX), ("_y", DY)):
        a.set_member("but_rcs", prop, lambda p=prop, d=delta: (a.member("but_sub", p), a.push(d), a.op(0x47)))  # Add2

    def on_enter_frame(f: Asm):
        # var t = this.getInstanceAtDepth(1).str; if (t.text != LABEL) t.text = LABEL;
        f.push("t")
        f.call_method(lambda: f.get("this"), "getInstanceAtDepth", [LABEL_DEPTH], pop=False)
        f.push("str"); f.op(0x4E); f.op(0x3C)  # DefineLocal t
        f.member("t", "text"); f.push(LABEL); f.op(0x49); skip = f.if_jump()  # Equals2 -> If (equal: skip)
        f.set_member("t", "text", lambda: f.push(LABEL))
        f.land(skip)
    a.get("but_rcs"); a.push("onEnterFrame")
    a.function("", on_enter_frame)
    a.op(0x4F)

    # Focus grid buttons.
    for src, dst, depth in (("hit_sub", "hit_rcs", 201), ("hit_sub_1", "hit_rcs_1", 202), ("hit_sub_2", "hit_rcs_2", 203)):
        a.call_method(lambda s=src: a.get(s), "duplicateMovieClip", [dst, depth])
        a.set_member(dst, "_y", lambda: a.push(HIT_Y))
    for clip in ("def_vol", "ok_vol", "can_vol"):
        a.set_member(clip, "_y", lambda c=clip: (a.member(c, "_y"), a.push(SHIFT), a.op(0x47)))

    def mov_focus(f: Asm):
        f.set_var("mSelectCursor", lambda: f.push(CURSOR))
        f.call_method(lambda: f.get("but_rcs"), "gotoAndPlay", ["focus"])
        f.external_call("PlayMenuSoundCue", 5)
    def mov_unfocus(f: Asm):
        f.call_method(lambda: f.get("but_rcs"), "gotoAndPlay", ["def"])
    def focus_out(f: Asm):
        f.set_member("hit_rcs", "focused", lambda: f.push(True))
    a.function("MovFocus_Recomp", mov_focus)
    a.function("MovUnFocus_Recomp", mov_unfocus)
    a.function("Focus_Recomp_Out", focus_out)
    for clip, event, handler in (("hit_rcs", "focusIn", "MovFocus_Recomp"), ("hit_rcs", "focusOut", "MovUnFocus_Recomp"),
                                 ("hit_rcs_1", "focusIn", "Focus_Recomp_Out"), ("hit_rcs_2", "focusIn", "Focus_Recomp_Out")):
        a.call_method(lambda c=clip: a.get(c), "addEventListener", [event, lambda: a.get("this"), handler])

    # A on the row.
    a.set_var("rcs_push", lambda: a.get("SelectButton_Push"))
    def push(f: Asm):
        f.get("mSelectCursor"); f.push(CURSOR); f.op(0x49); f.op(0x12)  # Equals2, Not
        other = f.if_jump()
        f.get("bPush"); skip = f.if_jump()  # already pushed (closing): nothing
        f.external_call("PlayMenuSoundCue", OPEN_CUE)
        f.land(skip)
        done = f.jump()
        f.land(other)
        f.push(0, "rcs_push"); f.op(0x3D); f.op(0x17)  # rcs_push()
        f.land(done)
    a.push("SelectButton_Push")
    a.function("", push)
    a.op(0x1D)
    a.op(0x00)  # End
    return bytes(a.code)


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--bin", type=Path, help="also write the raw bytes (LOLLIPOP_OPTMENU_AS)")
    args = parser.parse_args()
    code = build()
    if args.bin:
        args.bin.write_bytes(code)
    lines = ["// Generated by tools/option_menu_as.py: ActionScript 2 bytecode (a DoAction body).",
             f"constexpr uint8_t kRowScript[{len(code)}] = {{"]
    for i in range(0, len(code), 16):
        lines.append("    " + ", ".join(f"0x{b:02X}" for b in code[i:i + 16]) + ",")
    lines.append("};")
    out = Path(__file__).resolve().parent.parent / "runtime/kernel/option_menu_script.inc"
    out.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    print(f"{len(code)} bytes -> {out}")


if __name__ == "__main__":
    main()
