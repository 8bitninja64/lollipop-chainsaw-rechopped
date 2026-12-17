"""A small ActionScript 2 compiler: a JavaScript-like subset to SWF action bytecode (a DoAction body).

Enough for scripts patched into the game's Scaleform movies (tools/option_menu_as.py):
  statements   var, function declarations, if/else, while, for, break, continue, return,
               blocks, expression statements (assignments, ++/--, += -= *= /=, calls)
  expressions  numbers (int32 or double), strings, true/false/null/undefined, this,
               identifiers, a.b, a[i], calls, new X(...), [..] and {k: v} literals,
               function expressions, ?:, || &&, == != === !==, < > <= >=, + - * / %, ! - typeof
Names are resolved at run time by the player (GetVariable/SetVariable through the scope chain),
as Flash's own compiler does for DefineFunction (version 1) functions; no registers.
"""
from __future__ import annotations

import re
import struct

# Action codes.
END, NOT, POP, GETVAR, SETVAR, CALLFUNC, RETURN, MODULO, NEWOBJ = 0x00, 0x12, 0x17, 0x1C, 0x1D, 0x3D, 0x3E, 0x3F, 0x40
DEFLOCAL, DEFLOCAL2, INITARRAY, INITOBJ, TYPEOF = 0x3C, 0x41, 0x42, 0x43, 0x44
ADD2, LESS2, EQUALS2, DUP, GETMEMBER, SETMEMBER, CALLMETHOD = 0x47, 0x48, 0x49, 0x4C, 0x4E, 0x4F, 0x52
SUB, MUL, DIV, STRICTEQ, GREATER = 0x0B, 0x0C, 0x0D, 0x66, 0x67
PUSH, JUMP, IF, DEFFUNC = 0x96, 0x99, 0x9D, 0x9B


class CompileError(Exception):
    pass


# ---------------------------------------------------------------- tokens
TOKEN = re.compile(r"""
    (?P<ws>\s+|//[^\n]*|/\*.*?\*/)
  | (?P<num>0[xX][0-9a-fA-F]+|\d+\.\d*|\.\d+|\d+)
  | (?P<str>"(?:[^"\\\n]|\\.)*"|'(?:[^'\\\n]|\\.)*')
  | (?P<id>[A-Za-z_$][A-Za-z0-9_$]*)
  | (?P<op>===|!==|==|!=|<=|>=|&&|\|\||\+\+|--|\+=|-=|\*=|/=|[{}()\[\];,.?:=<>+\-*/%!])
""", re.S | re.X)
KEYWORDS = {"var", "function", "if", "else", "while", "for", "return", "break", "continue", "new",
            "true", "false", "null", "undefined", "this", "typeof"}


def unescape(body: str) -> str:
    out, i = [], 0
    while i < len(body):
        c = body[i]
        if c == "\\":
            i += 1
            e = body[i]
            if e == "n": out.append("\n")
            elif e == "t": out.append("\t")
            elif e == "r": out.append("\r")
            elif e == "x": out.append(chr(int(body[i + 1:i + 3], 16))); i += 2
            else: out.append(e)
        else:
            out.append(c)
        i += 1
    return "".join(out)


def tokenize(src: str):
    tokens, pos, line = [], 0, 1
    while pos < len(src):
        m = TOKEN.match(src, pos)
        if not m:
            raise CompileError(f"line {line}: unexpected {src[pos:pos + 12]!r}")
        kind, text = m.lastgroup, m.group()
        if kind != "ws":
            if kind == "id" and text in KEYWORDS: kind = "kw"
            if kind == "str": text = unescape(text[1:-1])
            tokens.append((kind, text, line))
        line += m.group().count("\n")
        pos = m.end()
    tokens.append(("eof", "", line))
    return tokens


# ---------------------------------------------------------------- parser (AST as tuples)
class Parser:
    def __init__(self, src):
        self.t = tokenize(src)
        self.i = 0

    def peek(self, k=0): return self.t[self.i + k]
    def at(self, text, k=0): return self.t[self.i + k][1] == text and self.t[self.i + k][0] in ("op", "kw")

    def take(self, text=None):
        tok = self.t[self.i]
        if text is not None and not (tok[1] == text and tok[0] in ("op", "kw")):
            raise CompileError(f"line {tok[2]}: expected {text!r}, found {tok[1]!r}")
        self.i += 1
        return tok

    def ident(self):
        tok = self.take()
        if tok[0] != "id": raise CompileError(f"line {tok[2]}: expected a name, found {tok[1]!r}")
        return tok[1]

    def program(self):
        body = []
        while self.peek()[0] != "eof": body.append(self.statement())
        return body

    def block(self):
        self.take("{")
        body = []
        while not self.at("}"): body.append(self.statement())
        self.take("}")
        return ("block", body)

    def statement(self):
        if self.at("{"): return self.block()
        if self.at(";"): self.take(); return ("block", [])
        if self.at("var"):
            s = self.var_decl(); self.take(";"); return s
        if self.at("function") and self.peek(1)[0] == "id":
            self.take()
            name = self.ident()
            params, body = self.function_rest()
            return ("funcdecl", name, params, body)
        if self.at("if"):
            self.take(); self.take("("); cond = self.expr(); self.take(")")
            then = self.statement()
            other = None
            if self.at("else"): self.take(); other = self.statement()
            return ("if", cond, then, other)
        if self.at("while"):
            self.take(); self.take("("); cond = self.expr(); self.take(")")
            return ("while", cond, self.statement())
        if self.at("for"):
            self.take(); self.take("(")
            init = None
            if self.at("var"): init = self.var_decl()
            elif not self.at(";"): init = ("expr", self.expr())
            self.take(";")
            cond = None if self.at(";") else self.expr()
            self.take(";")
            update = None if self.at(")") else ("expr", self.expr())
            self.take(")")
            return ("for", init, cond, update, self.statement())
        if self.at("return"):
            self.take()
            value = None if self.at(";") else self.expr()
            self.take(";")
            return ("return", value)
        if self.at("break") or self.at("continue"):
            word = self.take()[1]; self.take(";"); return (word,)
        e = self.expr(); self.take(";")
        return ("expr", e)

    def var_decl(self):
        self.take("var")
        decls = []
        while True:
            name = self.ident()
            init = None
            if self.at("="): self.take(); init = self.assign()
            decls.append((name, init))
            if not self.at(","): break
            self.take()
        return ("var", decls)

    def function_rest(self):
        self.take("(")
        params = []
        while not self.at(")"):
            params.append(self.ident())
            if self.at(","): self.take()
        self.take(")")
        return params, self.block()[1]

    def expr(self): return self.assign()

    def assign(self):
        left = self.ternary()
        for op in ("=", "+=", "-=", "*=", "/="):
            if self.at(op):
                self.take()
                if left[0] not in ("name", "member", "index"):
                    raise CompileError(f"line {self.peek()[2]}: cannot assign to this")
                return ("assign", op, left, self.assign())
        return left

    def ternary(self):
        cond = self.binary(0)
        if self.at("?"):
            self.take(); a = self.assign(); self.take(":"); b = self.assign()
            return ("cond", cond, a, b)
        return cond

    LEVELS = [("||",), ("&&",), ("==", "!=", "===", "!=="), ("<", ">", "<=", ">="), ("+", "-"), ("*", "/", "%")]

    def binary(self, level):
        if level == len(self.LEVELS): return self.unary()
        left = self.binary(level + 1)
        while any(self.at(op) for op in self.LEVELS[level]):
            op = self.take()[1]
            left = ("bin", op, left, self.binary(level + 1))
        return left

    def unary(self):
        for op in ("!", "-", "typeof"):
            if self.at(op): self.take(); return ("unary", op, self.unary())
        for op in ("++", "--"):
            if self.at(op):
                self.take(); target = self.unary()
                return ("assign", "+=" if op == "++" else "-=", target, ("num", 1))
        return self.postfix()

    def postfix(self):
        e = self.primary()
        while True:
            if self.at("."): self.take(); e = ("member", e, self.ident())
            elif self.at("["): self.take(); k = self.expr(); self.take("]"); e = ("index", e, k)
            elif self.at("("): e = ("call", e, self.args())
            elif self.at("++") or self.at("--"):
                op = self.take()[1]
                e = ("assign", "+=" if op == "++" else "-=", e, ("num", 1))
            else: return e

    def args(self):
        self.take("(")
        out = []
        while not self.at(")"):
            out.append(self.assign())
            if self.at(","): self.take()
        self.take(")")
        return out

    def primary(self):
        kind, text, line = self.peek()
        if kind == "num":
            self.take()
            return ("num", int(text, 16) if text.lower().startswith("0x") else (float(text) if "." in text else int(text)))
        if kind == "str": self.take(); return ("str", text)
        if kind == "id": self.take(); return ("name", text)
        if self.at("true") or self.at("false"): self.take(); return ("bool", text == "true")
        if self.at("null"): self.take(); return ("null",)
        if self.at("undefined"): self.take(); return ("undef",)
        if self.at("this"): self.take(); return ("name", "this")
        if self.at("("): self.take(); e = self.expr(); self.take(")"); return e
        if self.at("["):
            self.take()
            items = []
            while not self.at("]"):
                items.append(self.assign())
                if self.at(","): self.take()
            self.take("]")
            return ("array", items)
        if self.at("{"):
            self.take()
            pairs = []
            while not self.at("}"):
                key = self.take()[1]; self.take(":"); pairs.append((key, self.assign()))
                if self.at(","): self.take()
            self.take("}")
            return ("object", pairs)
        if self.at("function"):
            self.take()
            params, body = self.function_rest()
            return ("func", params, body)
        if self.at("new"):
            self.take()
            name = self.ident()
            return ("new", name, self.args() if self.at("(") else [])
        raise CompileError(f"line {line}: unexpected {text!r}")


# ---------------------------------------------------------------- code generation
class Code:
    def __init__(self):
        self.b = bytearray()
        self.loops = []  # (break patch list, continue target or patch list)

    def op(self, code, payload=b""):
        self.b.append(code)
        if code >= 0x80: self.b += struct.pack("<H", len(payload)) + payload

    def push(self, *values):
        p = bytearray()
        for v in values:
            if v is None: p += b"\x03"  # undefined
            elif v is True or v is False: p += bytes([5, int(v)])
            elif isinstance(v, int) and -2**31 <= v < 2**31: p += b"\x07" + struct.pack("<i", v)
            elif isinstance(v, (int, float)):
                lo_hi = struct.unpack("<II", struct.pack("<d", float(v)))
                p += b"\x06" + struct.pack("<II", lo_hi[1], lo_hi[0])  # SWF doubles: high word first
            elif isinstance(v, str): p += b"\x00" + v.encode("latin1") + b"\x00"
            elif isinstance(v, tuple) and v == ("null",): p += b"\x02"
            else: raise CompileError(f"cannot push {v!r}")
        self.op(PUSH, bytes(p))

    def branch(self, code):  # forward branch, returns the position to patch
        self.op(code, b"\0\0")
        return len(self.b)

    def land(self, at):
        struct.pack_into("<h", self.b, at - 2, len(self.b) - at)

    def back(self, code, target):  # branch to an earlier position
        self.op(code, b"\0\0")
        struct.pack_into("<h", self.b, len(self.b) - 2, target - len(self.b))


def gen_function(c: Code, name, params, body):
    inner = Code()
    for s in body: gen_stmt(inner, s)
    header = name.encode("latin1") + b"\0" + struct.pack("<H", len(params))
    for p in params: header += p.encode("latin1") + b"\0"
    header += struct.pack("<H", len(inner.b))
    if len(inner.b) > 0xFFFF: raise CompileError(f"function {name or '(anonymous)'} is too large")
    c.op(DEFFUNC, header)
    c.b += inner.b


def gen_stmt(c: Code, s):
    kind = s[0]
    if kind == "block":
        for x in s[1]: gen_stmt(c, x)
    elif kind == "var":
        for name, init in s[1]:
            if init is None: c.push(name); c.op(DEFLOCAL2)
            else: c.push(name); gen_expr(c, init); c.op(DEFLOCAL)
    elif kind == "funcdecl":
        gen_function(c, s[1], s[2], s[3])
    elif kind == "expr":
        e = s[1]
        if e[0] == "assign": gen_assign(c, e, value=False)
        else: gen_expr(c, e); c.op(POP)
    elif kind == "if":
        _, cond, then, other = s
        gen_expr(c, cond); c.op(NOT)
        to_else = c.branch(IF)
        gen_stmt(c, then)
        if other is not None:
            to_end = c.branch(JUMP)
            c.land(to_else)
            gen_stmt(c, other)
            c.land(to_end)
        else:
            c.land(to_else)
    elif kind in ("while", "for"):
        if kind == "for":
            _, init, cond, update, body = s
            if init is not None: gen_stmt(c, init)
        else:
            _, cond, body = s
            update = None
        top = len(c.b)
        exits = []
        if cond is not None:
            gen_expr(c, cond); c.op(NOT)
            exits.append(c.branch(IF))
        breaks, continues = [], []
        c.loops.append((breaks, continues))
        gen_stmt(c, body)
        c.loops.pop()
        for at in continues: c.land(at)
        if update is not None: gen_stmt(c, update)
        c.back(JUMP, top)
        for at in exits + breaks: c.land(at)
    elif kind in ("break", "continue"):
        if not c.loops: raise CompileError(f"{kind} outside a loop")
        (c.loops[-1][0] if kind == "break" else c.loops[-1][1]).append(c.branch(JUMP))
    elif kind == "return":
        if s[1] is None: c.push(None)
        else: gen_expr(c, s[1])
        c.op(RETURN)
    else:
        raise CompileError(f"unknown statement {kind}")


BINARY = {"+": [ADD2], "-": [SUB], "*": [MUL], "/": [DIV], "%": [MODULO], "<": [LESS2], ">": [GREATER],
          "<=": [GREATER, NOT], ">=": [LESS2, NOT], "==": [EQUALS2], "!=": [EQUALS2, NOT],
          "===": [STRICTEQ], "!==": [STRICTEQ, NOT]}


def gen_assign(c: Code, e, value: bool):
    if value: raise CompileError("an assignment used as a value is not supported")
    _, op, target, rhs = e

    def emit_rhs():
        if op == "=": gen_expr(c, rhs); return
        gen_expr(c, target); gen_expr(c, rhs)
        c.op({"+=": ADD2, "-=": SUB, "*=": MUL, "/=": DIV}[op])
    if target[0] == "name":
        c.push(target[1]); emit_rhs(); c.op(SETVAR)
    elif target[0] == "member":
        gen_expr(c, target[1]); c.push(target[2]); emit_rhs(); c.op(SETMEMBER)
    else:
        gen_expr(c, target[1]); gen_expr(c, target[2]); emit_rhs(); c.op(SETMEMBER)


def gen_expr(c: Code, e):
    kind = e[0]
    if kind == "num": c.push(e[1])
    elif kind == "str": c.push(e[1])
    elif kind == "bool": c.push(e[1])
    elif kind == "null": c.push(("null",))
    elif kind == "undef": c.push(None)
    elif kind == "name": c.push(e[1]); c.op(GETVAR)
    elif kind == "member": gen_expr(c, e[1]); c.push(e[2]); c.op(GETMEMBER)
    elif kind == "index": gen_expr(c, e[1]); gen_expr(c, e[2]); c.op(GETMEMBER)
    elif kind == "call":
        callee, args = e[1], e[2]
        for a in reversed(args): gen_expr(c, a)
        c.push(len(args))
        if callee[0] == "name": c.push(callee[1]); c.op(CALLFUNC)
        elif callee[0] == "member": gen_expr(c, callee[1]); c.push(callee[2]); c.op(CALLMETHOD)
        elif callee[0] == "index": gen_expr(c, callee[1]); gen_expr(c, callee[2]); c.op(CALLMETHOD)
        else: gen_expr(c, callee); c.push(None); c.op(CALLMETHOD)
    elif kind == "new":
        for a in reversed(e[2]): gen_expr(c, a)
        c.push(len(e[2]), e[1]); c.op(NEWOBJ)
    elif kind == "array":
        for a in reversed(e[1]): gen_expr(c, a)
        c.push(len(e[1])); c.op(INITARRAY)
    elif kind == "object":
        for key, v in e[1]: c.push(key); gen_expr(c, v)
        c.push(len(e[1])); c.op(INITOBJ)
    elif kind == "func": gen_function(c, "", e[1], e[2])
    elif kind == "unary":
        if e[1] == "!": gen_expr(c, e[2]); c.op(NOT)
        elif e[1] == "-": c.push(0); gen_expr(c, e[2]); c.op(SUB)
        else: gen_expr(c, e[2]); c.op(TYPEOF)
    elif kind == "bin":
        op, a, b = e[1], e[2], e[3]
        if op in ("&&", "||"):
            gen_expr(c, a); c.op(DUP)
            if op == "&&": c.op(NOT)
            done = c.branch(IF)
            c.op(POP); gen_expr(c, b)
            c.land(done)
        else:
            gen_expr(c, a); gen_expr(c, b)
            for code in BINARY[op]: c.op(code)
    elif kind == "cond":
        gen_expr(c, e[1])
        to_then = c.branch(IF)
        gen_expr(c, e[3])
        to_end = c.branch(JUMP)
        c.land(to_then)
        gen_expr(c, e[2])
        c.land(to_end)
    elif kind == "assign": gen_assign(c, e, value=True)
    else: raise CompileError(f"unknown expression {kind}")


def compile_script(src: str) -> bytes:
    c = Code()
    for s in Parser(src).program(): gen_stmt(c, s)
    c.op(END)
    return bytes(c.b)
