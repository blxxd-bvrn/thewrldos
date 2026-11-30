#!/usr/bin/env python3
"""Signatures of the built-in Win32 API functions, for WoW64 (src/win32/wow64.c).

A 32-bit program calls an API with its arguments on the stack in 4-byte slots (8 for 64-bit
integers and doubles) and, for stdcall functions, expects the callee to pop them. The 64-bit
implementations take them in registers. To translate, the kernel needs each function's
argument kinds, return kind and convention, which this reads from the sources:

  c TU file.i out.inc      a C file preprocessed with -DWOW_SCAN (WINAPI -> WOWSTD, CDECL ->
                           WOWCDECL), so #ifdefs and included .inc files are as compiled.
                           Writes a table of { function, signature } for the "wowsigs" section.
  rust out.inc files.rs    the winapi! blocks and api_table! lists of the Rust modules: a table
                           of { group, exported name, signature }.

A signature is "R:ARGS" plus ":c" for cdecl and ":v" for variadic. Kinds:
  i  32-bit integer        p  pointer-sized, unsigned (pointers, handles, WPARAM, SIZE_T)
  s  pointer-sized, signed (LPARAM, LRESULT, INT_PTR)
  P  a pointer to something pointer-sized (HANDLE *, char **, SIZE_T *): 8 bytes on x64, 4 on x86
  q  64-bit integer or an 8-byte struct by value (POINT, SIZE, FILETIME, LARGE_INTEGER)
  f  float   d  double   v  (return only) void   X  something else (a larger struct by value)
"""
import re, sys

Q64 = {"int64_t", "uint64_t", "LONGLONG", "ULONGLONG", "__int64", "INT64", "UINT64", "DWORD64", "ULONG64", "LONG64", "QWORD", "time64_t", "__time64_t"}
PU = {"uintptr_t", "size_t", "SIZE_T", "ULONG_PTR", "UINT_PTR", "DWORD_PTR", "WPARAM", "__SIZE_TYPE__", "__UINTPTR_TYPE__"}
PS = {"intptr_t", "ssize_t", "ptrdiff_t", "LONG_PTR", "INT_PTR", "LPARAM", "LRESULT", "SSIZE_T", "__INTPTR_TYPE__", "__PTRDIFF_TYPE__"}
STRUCT8 = {"POINT", "POINT32", "POINTL", "SIZE", "SIZE32", "SIZEL", "FILETIME", "LARGE_INTEGER", "ULARGE_INTEGER", "LUID", "D3DCOLORVALUE8"}
STRUCT4 = {"COORD", "POINTS"}
QUALS = {"const", "volatile", "struct", "union", "enum", "static", "inline", "__inline", "__inline__", "extern", "register", "signed", "restrict", "__restrict"}

def strip_attrs(s):
    # remove __attribute__((...)) with balanced parentheses
    out, i = "", 0
    while True:
        j = s.find("__attribute__", i)
        if j < 0: return out + s[i:]
        out += s[i:j]
        k = s.find("(", j)
        if k < 0: return out
        depth, m = 0, k
        while m < len(s):
            if s[m] == "(": depth += 1
            elif s[m] == ")":
                depth -= 1
                if depth == 0: break
            m += 1
        i = m + 1

class Types:
    def __init__(self, text):
        self.td = {}
        self.structs = set()
        # typedef struct/union ... NAME;  (bodies are skipped by matching braces)
        i = 0
        while True:
            j = text.find("typedef", i)
            if j < 0: break
            if j > 0 and (text[j - 1].isalnum() or text[j - 1] == "_"): i = j + 7; continue
            k, depth = j, 0
            while k < len(text):
                c = text[k]
                if c == "{": depth += 1
                elif c == "}": depth -= 1
                elif c == ";" and depth == 0: break
                k += 1
            body = strip_attrs(text[j + 7:k]).strip()
            i = k + 1
            if "(" in body and "{" not in body: continue          # function pointer typedef: a pointer
            is_struct = bool(re.match(r"(struct|union)\b", body)) and "{" in body
            if "{" in body:
                tail = body[body.rfind("}") + 1:]
                names = [n.strip() for n in tail.split(",")]
                for n in names:
                    m = re.match(r"(\**)\s*(\w+)\s*(\[.*\])?$", n)
                    if not m: continue
                    if m.group(1) or m.group(3): self.td[m.group(2)] = "void *"
                    elif is_struct: self.structs.add(m.group(2)); self.td[m.group(2)] = "struct " + m.group(2)
                    else: self.td[m.group(2)] = "int"                # enum
                continue
            parts = body.split(",")
            m = re.match(r"(.*?[\s\*])(\w+)\s*(\[.*\])?$", parts[0].strip())
            if not m: continue
            base = m.group(1).strip()
            self.td[m.group(2)] = base + (" *" if m.group(3) else "")
            for extra in parts[1:]:
                mm = re.match(r"(\**)\s*(\w+)\s*(\[.*\])?$", extra.strip())
                if mm: self.td[mm.group(2)] = base + (" *" * len(mm.group(1))) + (" *" if mm.group(3) else "")
            if re.match(r"(struct|union)\b", base) and "*" not in base:
                self.structs.add(m.group(2))

    def resolve(self, name, depth=0):
        """A type name to (kind, struct name or None): follows typedefs to a known kind."""
        if name in Q64: return "q"
        if name in PU: return "p"
        if name in PS: return "s"
        if name in STRUCT8: return "q"
        if name in STRUCT4: return "i"
        if name in ("double",): return "d"
        if name in ("float",): return "f"
        if name == "void": return "v"
        d = self.td.get(name)
        if d is None or depth > 20:
            if name in self.structs: return "X"
            return "i"
        if "*" in d: return "p"
        return self.classify_base(d, depth + 1)

    def classify_base(self, text, depth=0):
        toks = [t for t in re.findall(r"\w+", text) if t not in QUALS]
        if not toks: return "i"
        if "double" in toks: return "d"
        if "float" in toks: return "f"
        if toks.count("long") >= 2: return "q"
        if "long" in toks: return "p" if "unsigned" in toks else "s"
        if toks[0] == "void" and len(toks) == 1: return "v"
        if text.strip().startswith("struct") or text.strip().startswith("union"):
            nm = toks[-1] if toks else ""
            if nm in STRUCT8: return "q"
            if nm in STRUCT4: return "i"
            return "X"
        named = [t for t in toks if t not in ("unsigned", "int", "short", "char", "long", "_Bool", "bool")]
        if named: return self.resolve(named[0], depth)
        return "i"

    def is_ptrsize(self, name, depth=0):
        """Is the type pointer-sized (8 bytes on x64, 4 on x86)?"""
        if name in PU or name in PS: return True
        if name in Q64: return False
        d = self.td.get(name)
        if d is None or depth > 20: return False
        if "*" in d: return True
        toks = [t for t in re.findall(r"\w+", d) if t not in QUALS]
        if toks.count("long") == 1: return True
        named = [t for t in toks if t not in ("unsigned", "int", "short", "char", "long")]
        return bool(named) and self.is_ptrsize(named[0], depth + 1)

def split_params(s):
    out, depth, cur = [], 0, ""
    for c in s:
        if c in "(<[": depth += 1
        elif c in ")>]": depth -= 1
        if c == "," and depth == 0: out.append(cur); cur = ""
        else: cur += c
    if cur.strip(): out.append(cur)
    return [p.strip() for p in out]

def c_param_kind(p, ty):
    p = strip_attrs(p)
    if p in ("void", ""): return ""
    if p == "...": return "..."
    if "(" in p or "[" in p: return "p"
    if "*" in p:
        stars = p.count("*")
        if stars >= 2: return "P"
        base = p[:p.find("*")]
        toks = [t for t in re.findall(r"\w+", base) if t not in QUALS]
        if not toks: return "p"
        if toks.count("long") == 1 and "long" in toks and len([t for t in toks if t not in ("unsigned", "long", "int")]) == 0: return "P"
        named = [t for t in toks if t not in ("unsigned", "int", "short", "char", "long", "void", "_Bool")]
        if named and ty.is_ptrsize(named[0]): return "P"
        return "p"
    toks = [t for t in re.findall(r"\w+", p) if t not in QUALS]
    # drop the parameter's own name (the last identifier, when there are two or more words)
    if len(toks) >= 2 and toks[-1] not in ("int", "long", "short", "char", "unsigned", "double", "float"): toks = toks[:-1]
    base = " ".join(toks)
    if p.lstrip().startswith(("struct", "union")): base = "struct " + base
    k = ty.classify_base(base)
    return "i" if k == "v" else k

def c_ret_kind(r, ty):
    r = strip_attrs(r)
    if "*" in r: return "p"
    toks = [t for t in re.findall(r"\w+", r) if t not in QUALS]
    if not toks: return "i"
    return ty.classify_base(r)

DEF = re.compile(r"([A-Za-z_][\w\s\*]*?)\b(WOWSTD|WOWCDECL)\s*(?:__attribute__\s*\(\((?:[^()]|\([^()]*\))*\)\)\s*)*([A-Za-z_]\w*)\s*\(")

def scan_c(tu, text):
    ty = Types(text)
    sigs, seen = [], set()
    for m in DEF.finditer(text):
        name = m.group(3)
        # the parameter list, to the matching parenthesis
        i, depth = m.end(), 1
        while i < len(text) and depth:
            if text[i] == "(": depth += 1
            elif text[i] == ")": depth -= 1
            i += 1
        params = text[m.end():i - 1]
        j = i
        while j < len(text) and text[j] in " \t\r\n": j += 1
        if j >= len(text) or text[j] != "{": continue                  # a declaration or a cast, not a definition
        ret = m.group(1)
        ret = ret.split(";")[-1].split("}")[-1]
        if name in seen: continue
        seen.add(name)
        rk = c_ret_kind(ret, ty)
        args, var = "", False
        for p in split_params(params):
            k = c_param_kind(p, ty)
            if k == "...": var = True
            else: args += k
        flags = (":c" if m.group(2) == "WOWCDECL" else "") + (":v" if var else "")
        if var and ":c" not in flags: flags = ":c" + flags                # variadic functions are cdecl
        sigs.append((name, "%s:%s%s" % (rk, args, flags)))
    return sigs

def write_c(tu, sigs, out):
    with open(out, "w") as f:
        f.write("/* generated by tools/gen_wow_sigs.py from src/win32/%s.c - do not edit */\n" % tu)
        if not sigs:
            f.write("/* (no API functions) */\n"); return
        f.write("static const struct { const void *fn; const char *sig; } wowsig_%s[] __attribute__((section(\"wowsigs\"), used, aligned(16))) = {\n" % re.sub(r"\W", "_", tu))
        for n, s in sigs: f.write("    { (const void *)%s, \"%s\" },\n" % (n, s))
        f.write("};\n")

# ---------------------------------------------------------------- Rust

RUST_PRIM = {"u64": "q", "i64": "q", "f64": "d", "f32": "f", "usize": "p", "isize": "s", "u32": "i", "i32": "i", "u16": "i", "i16": "i",
             "u8": "i", "i8": "i", "bool": "i", "CBool": "i", "c_int": "i", "c_uint": "i", "c_long": "s", "c_ulong": "p", "()": "v"}

def rust_kind(t, aliases, ret=False):
    t = t.strip()
    t = aliases.get(t, t)
    t = aliases.get(t, t)
    if t.startswith(("*const", "*mut", "&")):
        inner = re.sub(r"^(\*const|\*mut|&mut|&)\s*", "", t).strip()
        inner = aliases.get(inner, inner)
        if ret: return "p"
        if inner.startswith(("*const", "*mut")) or inner in ("usize", "isize") or inner.startswith("Option<"): return "P"
        return "p"
    if t.startswith("Option<") or t.startswith("winfn!") or t.startswith("unsafe extern"): return "p"
    return RUST_PRIM.get(t, "i")

def scan_rust(paths):
    sigs = []
    for path in paths:
        src = open(path).read()
        aliases = dict(re.findall(r"^\s*type\s+(\w+)\s*=\s*([^;]+);", src, re.M))
        fns = {}
        for blk in re.finditer(r"winapi!\s*\{", src):
            i, depth = blk.end(), 1
            start = i
            while i < len(src) and depth:
                if src[i] == "{": depth += 1
                elif src[i] == "}": depth -= 1
                i += 1
            body = src[start:i - 1]
            for fm in re.finditer(r"\bfn\s+(\w+)\s*\(", body):
                j, d = fm.end(), 1
                while j < len(body) and d:
                    if body[j] == "(": d += 1
                    elif body[j] == ")": d -= 1
                    j += 1
                params = body[fm.end():j - 1]
                rest = body[j:j + 200]
                rm = re.match(r"\s*->\s*([^{]+?)\s*\{", rest)
                ret = rm.group(1) if rm else "()"
                args = ""
                for p in split_params(params):
                    if ":" not in p: continue
                    args += rust_kind(p.split(":", 1)[1], aliases)
                fns[fm.group(1)] = "%s:%s" % (rust_kind(ret, aliases, True), args)
        for tm in re.finditer(r"api_table!\s*\{\s*(\w+)\s*;(.*?)\}", src, re.S):
            for gm in re.finditer(r"\"(\w+)\"\s*:(.*?);", tm.group(2), re.S):
                group = gm.group(1)
                for ent in gm.group(2).split(","):
                    ent = ent.strip()
                    if not ent: continue
                    mm = re.match(r"(\w+)\s*(?:=\s*\"([^\"]+)\")?", ent)
                    if not mm or mm.group(1) not in fns: continue
                    sigs.append((group, mm.group(2) or mm.group(1), fns[mm.group(1)]))
    return sigs

def main():
    mode = sys.argv[1]
    if mode == "c":
        tu, src, out = sys.argv[2], sys.argv[3], sys.argv[4]
        text = open(src, errors="replace").read()
        sigs = scan_c(tu, text)
        write_c(tu, sigs, out)
        bad = [n for n, s in sigs if "X" in s]
        print("  wow64: %s: %d API signatures%s" % (tu, len(sigs), (" (by-value structs, need a translator: %s)" % " ".join(bad[:8])) if bad else ""))
    elif mode == "rust":
        out = sys.argv[2]
        sigs = scan_rust(sys.argv[3:])
        with open(out, "w") as f:
            f.write("/* generated by tools/gen_wow_sigs.py from the Rust winapi! modules - do not edit */\n")
            f.write("static const struct { const char *group, *name, *sig; } wowsig_rust[] = {\n")
            for g, n, s in sigs: f.write("    { \"%s\", \"%s\", \"%s\" },\n" % (g, n, s))
            f.write("    { 0, 0, 0 }\n};\n")
        print("  wow64: rust: %d API signatures" % len(sigs))
    else:
        sys.exit("usage: gen_wow_sigs.py c TU file.i out | rust out files.rs")

if __name__ == "__main__":
    main()
