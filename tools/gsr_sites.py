"""Scan lifted Grief Syndrome C for D3D / D3DX call sites and write the S2 hook table.

Reads generated/game-x86, classifies every RECOMP_ICALL inside the spec section 1
functions, and writes:

  work/relay-2026-11-26/gsr-sites.md
  tools/gsr_hooks.py
  app/native/host/gsr_vcalls.c
  app/native/host/gsr_poison.c

A D3D vcall or a non-math D3DX import inside a KEEP function is hooked. The lifter
rewrites every copy of that site comment (it only fails when the count is 0).
Game thiscalls are left on the lifted path.
"""
from __future__ import annotations

import re
import sys
from collections import Counter, defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "reference/pcrecomp"))
from tools.pe.pe_analyze import analyze_pe, build_iat_map  # noqa: E402

GEN = ROOT / "generated" / "game-x86"
SPEC = ROOT / "work" / "relay-2026-11-26" / "native-render-spec.md"
OUT_MD = ROOT / "work" / "relay-2026-11-26" / "gsr-sites.md"
OUT_HOOKS = ROOT / "tools" / "gsr_hooks.py"
OUT_VCALLS = ROOT / "app" / "native" / "host" / "gsr_vcalls.c"
OUT_POISON = ROOT / "app" / "native" / "host" / "gsr_poison.c"

# Body of the 0x46C5B0 thunk. It is its own lifted function.
EXTRA_KEEP = {0x469450}

REPLACE = {
    0x4B33F0, 0x4BA6D0, 0x4BA780, 0x4BA930, 0x4BA990, 0x4BA9D0,
    0x4BB360, 0x4BB3E0, 0x4C1770, 0x4C1860, 0x4C5110, 0x4E9AE0,
}

DEVICE_GLOBALS = {0x6ABF34, 0x6AB48C}
D3D9_GLOBALS = {0x6ABF30}
SWAP_GLOBALS = {0x6ABF38}
EFFECT_GLOBALS = {0x6AB548}
POOL_GLOBALS = {0x6A9A94}

EFFECT_FUNCS = {
    0x491660, 0x491830, 0x499CF0, 0x499FF0, 0x49A360, 0x49A7B0,
    0x4C83E0, 0x4C8430, 0x4C87D0, 0x4C8E40,
}
TEXTURE_FUNCS = {0x4B2B30, 0x4B2C50, 0x4B6420, 0x4B65E0, 0x4B6820, 0x4BB2D0, 0x4921A0, 0x4D7450}

MATH_PREFIXES = ("D3DXMatrix", "D3DXVec", "D3DXQuaternion", "D3DXPlane", "D3DXColor", "D3DXFloat")

# Imports that create or reflect COM objects. nargs is the stdcall count.
D3DX_NARGS = {
    "D3DXCreateEffectPool": 1,
    "D3DXCreateEffect": 9,
    "D3DXCreateEffectEx": 12,
    "D3DXCreateTexture": 8,
    "D3DXCreateTextureFromFileInMemory": 4,
    "D3DXCreateTextureFromFileInMemoryEx": 15,
    "D3DXCreateCubeTexture": 7,
    "D3DXCreateCubeTextureFromFileInMemory": 4,
    "D3DXCreateCubeTextureFromFileInMemoryEx": 14,
    "D3DXCreateVolumeTexture": 9,
    "D3DXCreateVolumeTextureFromFileInMemory": 4,
    "D3DXGetShaderInputSemantics": 3,
    "D3DXGetShaderSamplers": 3,
    "D3DXGetShaderConstantTable": 2,
    "D3DXGetShaderConstantTableEx": 3,
}

TODO_NARGS = {
    "GetVolumeLevel": 3,
    "LockBox": 5,
    "UnlockBox": 2,
    "ConstantAccess": 2,
}

IFACE_ID = {
    "IDirect3DDevice9": 0,
    "IDirect3D9": 1,
    "IDirect3DSwapChain9": 2,
    "IDirect3DTexture9": 3,
    "IDirect3DCubeTexture9": 4,
    "IDirect3DVolumeTexture9": 5,
    "IDirect3DSurface9": 6,
    "IDirect3DVertexBuffer9": 7,
    "IDirect3DIndexBuffer9": 8,
    "IDirect3DVertexDeclaration9": 9,
    "IDirect3DVertexShader9": 10,
    "IDirect3DPixelShader9": 11,
    "ID3DXEffect": 12,
    "ID3DXEffectPool": 13,
    "IDirect3DStateBlock9": 14,
    "IDirect3DQuery9": 15,
}

# Hand-written bodies. Everything else is gsr_pop_ok(nargs, name).
SPECIAL = {
    "IDirect3DDevice9::TestCooperativeLevel": "gsr_dev_test_coop",
    "IDirect3DDevice9::GetDeviceCaps": "gsr_dev_get_caps",
    "IDirect3DDevice9::GetSwapChain": "gsr_dev_get_swap",
    "IDirect3DDevice9::GetBackBuffer": "gsr_dev_get_backbuffer",
    "IDirect3DDevice9::GetRenderTarget": "gsr_dev_get_rt",
    "IDirect3DDevice9::GetDepthStencilSurface": "gsr_dev_get_ds",
    "IDirect3DDevice9::BeginScene": "gsr_dev_begin",
    "IDirect3DDevice9::EndScene": "gsr_dev_end",
    "IDirect3DDevice9::Clear": "gsr_dev_clear",
    "IDirect3DDevice9::SetRenderState": "gsr_dev_set_rs",
    "IDirect3DDevice9::GetRenderState": "gsr_dev_get_rs",
    "IDirect3DDevice9::SetTexture": "gsr_dev_set_texture",
    "IDirect3DDevice9::GetTexture": "gsr_dev_get_texture",
    "IDirect3DDevice9::SetTextureStageState": "gsr_dev_set_tss",
    "IDirect3DDevice9::GetTextureStageState": "gsr_dev_get_tss",
    "IDirect3DDevice9::SetSamplerState": "gsr_dev_set_ss",
    "IDirect3DDevice9::GetSamplerState": "gsr_dev_get_ss",
    "IDirect3DDevice9::SetFVF": "gsr_dev_set_fvf",
    "IDirect3DDevice9::GetFVF": "gsr_dev_get_fvf",
    "IDirect3DDevice9::SetVertexShader": "gsr_dev_set_vs",
    "IDirect3DDevice9::SetPixelShader": "gsr_dev_set_ps",
    "IDirect3DDevice9::SetPixelShaderConstantF": "gsr_dev_set_psc_f",
    "IDirect3DDevice9::GetPixelShader": "gsr_dev_get_ps",
    "IDirect3DDevice9::SetTransform": "gsr_dev_set_xform",
    "IDirect3DDevice9::SetViewport": "gsr_dev_set_vp",
    "IDirect3DDevice9::GetViewport": "gsr_dev_get_vp",
    "IDirect3DDevice9::DrawPrimitiveUP": "gsr_dev_draw_up",
    "IDirect3DDevice9::CreateVertexDeclaration": "gsr_dev_create_decl",
    "IDirect3DDevice9::SetVertexDeclaration": "gsr_dev_set_decl",
    "IDirect3DDevice9::SetRenderTarget": "gsr_dev_set_rt",
    "IDirect3DDevice9::SetDepthStencilSurface": "gsr_dev_set_ds",
    "IDirect3DDevice9::CreateTexture": "gsr_dev_create_texture",
    "IDirect3DDevice9::CreateRenderTarget": "gsr_dev_create_rt",
    "IDirect3DDevice9::CreateDepthStencilSurface": "gsr_dev_create_ds",
    "IDirect3DDevice9::CreateAdditionalSwapChain": "gsr_dev_extra_swap",
    "IDirect3DDevice9::CreatePixelShader": "gsr_dev_create_ps",
    "IDirect3DDevice9::CreateVertexShader": "gsr_dev_create_vs",
    "IDirect3DDevice9::Present": "gsr_dev_present",
    "IDirect3DDevice9::Reset": "gsr_dev_reset",
    "IDirect3DDevice9::GetDisplayMode": "gsr_dev_get_display_mode",
    "IDirect3DSwapChain9::Present": "gsr_swap_present",
    "IDirect3DSwapChain9::GetBackBuffer": "gsr_swap_get_backbuffer",
    "IDirect3DTexture9::GetLevelDesc": "gsr_tex_get_level_desc",
    "IDirect3DTexture9::GetSurfaceLevel": "gsr_tex_get_surface",
    "IDirect3DTexture9::LockRect": "gsr_tex_lock",
    "IDirect3DTexture9::UnlockRect": "gsr_tex_unlock",
    "IDirect3DTexture9::GetLevelCount": "gsr_tex_level_count",
    "IDirect3DTexture9::AddDirtyRect": "gsr_pop_ok_named",
    "IDirect3DCubeTexture9::GetLevelDesc": "gsr_tex_get_level_desc",
    "IDirect3DCubeTexture9::LockRect": "gsr_tex_lock",
    "IDirect3DCubeTexture9::UnlockRect": "gsr_tex_unlock",
    "IDirect3DCubeTexture9::GetCubeMapSurface": "gsr_cube_get_surface",
    "IDirect3DSurface9::GetDesc": "gsr_surf_get_desc",
    "IDirect3DSurface9::LockRect": "gsr_surf_lock",
    "IDirect3DSurface9::UnlockRect": "gsr_surf_unlock",
    "IDirect3DVertexDeclaration9::GetDeclaration": "gsr_decl_get",
    "IUnknown::QueryInterface": "gsr_cell_qi",
    "IUnknown::AddRef": "gsr_cell_addref_hook",
    "IUnknown::Release": "gsr_cell_release_hook",
    "d3dx9_43.dll::D3DXCreateEffectPool": "gsr_d3dx_create_pool",
    "d3dx9_43.dll::D3DXCreateEffect": "gsr_d3dx_create_effect",
    "d3dx9_43.dll::D3DXCreateTexture": "gsr_d3dx_create_texture",
    "d3dx9_43.dll::D3DXCreateTextureFromFileInMemory": "gsr_d3dx_tex_file",
    "d3dx9_43.dll::D3DXCreateTextureFromFileInMemoryEx": "gsr_d3dx_tex_file_ex",
    "d3dx9_43.dll::D3DXCreateCubeTextureFromFileInMemory": "gsr_d3dx_cube_file",
    "d3dx9_43.dll::D3DXCreateCubeTextureFromFileInMemoryEx": "gsr_d3dx_cube_file_ex",
    "d3dx9_43.dll::D3DXGetShaderInputSemantics": "gsr_d3dx_semantics",
    "d3dx9_43.dll::D3DXGetShaderSamplers": "gsr_d3dx_samplers",
}

FN_RE = re.compile(r"^void (sub_([0-9A-F]{8}))\(void\)")
ICALL_RE = re.compile(r"RECOMP_ICALL\((.*?)\);\s*/\* 0x([0-9A-F]+): call")
SLOT_RE = re.compile(r"^(\w+) = MEM32\((\w+) \+ (0x[0-9A-F]+)\);")
VT_RE = re.compile(r"^(\w+) = MEM32\((.+)\);")
PUSH_RE = re.compile(r"^PUSH32\(esp, (.+)\);")
ASSIGN_RE = re.compile(r"^(\w+) = (.+);")
POP_SAVE_RE = re.compile(r"^(ebx|esi|edi|ebp) = POP32_VAL\(esp\);")
CALLEE_SAVE_REGS = ("ebx", "esi", "edi", "ebp")

# Flag noise between `reg = MEM32(obj)` and `slot = MEM32(reg + off)` is often
# more than 7 lines (Clear at 0x004694B7, later GetPixelShader copies). The
# search still takes the nearest load, so a site that already matched inside
# 7 lines keeps that load.
VT_LOOKBACK = 24


def prologue_save_lines(lines):
    """Absolute line indexes of the prologue push of a popped callee-save.

    MSVC pushes ebx/esi/edi/ebp once in the prologue and pops them in every
    epilogue, then pushes the same register again when it is a stdcall
    argument. Only the first push is the save. The object register is not
    dropped; classify_vcall enforces that.
    """
    first = {}
    popped = set()
    for index, line in enumerate(lines):
        text = line.strip()
        pm = PUSH_RE.match(text)
        if pm:
            arg = pm.group(1).strip()
            if arg in CALLEE_SAVE_REGS and arg not in first:
                first[arg] = index
        mm = POP_SAVE_RE.match(text)
        if mm:
            popped.add(mm.group(1))
    return {index for reg, index in first.items() if reg in popped}


def spec_keep():
    text = SPEC.read_text(encoding="utf-8")
    keep = set(EXTRA_KEEP)
    replace = set()
    for line in text.splitlines():
        if not line.startswith("### 0x"):
            continue
        addr = int(line.split()[1], 16)
        if "REPLACE" in line:
            replace.add(addr)
        elif "KEEP-LIFTED" in line:
            keep.add(addr)
    return keep, replace


def parse_methods():
    """Return {iface: [(name, nargs, offset), ...]} in vtable order."""
    nargs = {}
    for path in (ROOT / "app/native/host").glob("*.c"):
        text = path.read_text(encoding="utf-8", errors="replace")
        for prefix, name, n in re.findall(r"COM_METHOD\((\w+), (\w+), (\d+)\)", text):
            nargs[(prefix, name)] = int(n)
        for prefix, name in re.findall(r"COM_TODO\((\w+), (\w+)\)", text):
            nargs.setdefault((prefix, name), TODO_NARGS.get(name, 1))
    ifaces = {}
    # d3d9_device.c and d3d9_resource.c (COM vtables) are deleted. Poison slots
    # for those interfaces live in gsr_poison.c and are not parsed here.
    for path in (
        ROOT / "app/native/host/d3dx43_effect.c",
    ):
        text = path.read_text(encoding="utf-8", errors="replace")
        for body in re.findall(r"static const void_fn \w+(?:\[\d*\])? = \{([^;]+)\};", text):
            names = [n.strip() for n in body.replace("\n", " ").split(",") if n.strip()]
            after = text[text.find(body) + len(body):text.find(body) + len(body) + 400]
            cls = re.search(r'static void_com_class \w+ = \{ "([^"]+)"', after)
            if not cls:
                continue
            iface = cls.group(1)
            methods = []
            for index, fn in enumerate(names):
                prefix, _, meth = fn.partition("_")
                n = nargs.get((prefix, meth))
                if n is None:
                    n = TODO_NARGS.get(meth, 1)
                methods.append((meth, n, index * 4))
            ifaces[iface] = methods
    return ifaces


def load_functions():
    functions = []
    for path in sorted(GEN.glob("recomp_*.c")):
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
        starts = [i for i, line in enumerate(lines) if FN_RE.match(line)]
        for n, start in enumerate(starts):
            m = FN_RE.match(lines[start])
            end = starts[n + 1] if n + 1 < len(starts) else len(lines)
            functions.append((int(m.group(2), 16), lines[start:end], path.name))
    return functions


def trace_object(window, reg):
    """Walk a few assignments back to a known global or an expression."""
    for line in reversed(window[-8:]):
        m = ASSIGN_RE.match(line.strip())
        if not m or m.group(1) != reg:
            continue
        expr = m.group(2).strip()
        mem = re.fullmatch(r"MEM32\((0x[0-9A-F]+)\)", expr)
        if mem:
            return int(mem.group(1), 16), expr
        inner = re.fullmatch(r"(\w+)", expr)
        if inner:
            reg = inner.group(1)
            continue
        return None, expr
    return None, reg


# Lines between a pre-pushed argument and the vtable load. A real stop
# (call, branch, stack adjust) ends the run so a previous call's pushes
# are not counted.
_PRE_SKIP = re.compile(
    r"^(?:"
    r"L_[0-9A-F]+:|"
    r"/\*.*\*/|"
    r"(?:_cf|_flag_\w+) = .+|"
    r"_xmm\[[^\]]+\](?:\.u\d+\[[^\]]+\])? = .+|"
    r"SET_[A-Z0-9]+\(.+\)|"
    r"\w+ = .+|"
    r"MEM\d*\(.+\) = .+"
    r")$"
)
_PRE_STOP = re.compile(
    r"^(?:RECOMP_|goto |if |esp = |esp \+= |\{|\}|return\b|POP32)"
)


def pre_pushes(window, vt_at):
    """PUSH32s before the vtable load, skipping setup between the args and the load.

    A run of callee-saved pushes (ebx, esi, edi, plus a cookie) is the MSVC
    prologue, not arguments. Stack allocation, calls and branches end the walk.
    Each item is (window index, argument text).
    """
    found = []
    gap = 0
    max_gap = 12
    for index in range(vt_at - 1, -1, -1):
        text = window[index].strip()
        if not text or text.startswith("L_") or text.startswith("/*"):
            continue
        if (
            _PRE_STOP.match(text)
            or "POP32" in text
            or "esp +=" in text
            or text.startswith("esp =")
            or text.startswith("ebp = esp")
        ):
            break
        pm = PUSH_RE.match(text)
        if pm:
            if gap > max_gap:
                break
            found.append((index, pm.group(1).strip()))
            gap = 0
            continue
        if _PRE_SKIP.match(text):
            gap += 1
            if gap > max_gap and not found:
                break
            continue
        break
    found.reverse()
    # Drop a leading `push ebx; push esi; push edi` prologue and an adjacent cookie.
    args = [arg for _, arg in found]
    for index in range(len(args) - 2):
        if args[index:index + 3] == ["ebx", "esi", "edi"]:
            drop = {index, index + 1, index + 2}
            if index + 3 < len(args) and args[index + 3] in ("eax", "ecx", "ebp"):
                drop.add(index + 3)
            if index > 0 and args[index - 1] in ("eax", "ecx", "ebp"):
                drop.add(index - 1)
            found = [pair for n, pair in enumerate(found) if n not in drop]
            break
    return found


def classify_vcall(window, expr, caller, ifaces, win_base=0, save_lines=()):
    called = expr.strip()
    slot_line = None
    slot_at = None
    for i, line in enumerate(window):
        m = SLOT_RE.match(line.strip())
        if m and m.group(1) == called:
            slot_line = m
            slot_at = i
    if slot_line is None:
        return None
    offset = int(slot_line.group(3), 16)
    base = slot_line.group(2)
    vt_at = None
    obj_reg = None
    for i in range(slot_at - 1, max(-1, slot_at - (VT_LOOKBACK + 1)), -1):
        m = VT_RE.match(window[i].strip())
        if m and m.group(1) == base:
            vt_at = i
            obj_reg = m.group(2).strip()
            break
    if vt_at is None or not re.fullmatch(r"\w+", obj_reg or ""):
        return None
    pairs = pre_pushes(window, vt_at)
    for index in range(vt_at + 1, len(window)):
        pm = PUSH_RE.match(window[index].strip())
        if pm:
            pairs.append((index, pm.group(1).strip()))
    pushes = []
    for index, arg in pairs:
        if (win_base + index) in save_lines and arg != obj_reg:
            continue
        pushes.append(arg)
    if obj_reg not in pushes and f"({obj_reg})" not in "".join(pushes):
        # thiscall leaves `this` in ecx. A COM call pushes it.
        return None
    nargs = len(pushes)
    global_va, obj_expr = trace_object(window[:vt_at + 1], obj_reg)
    candidates = []
    for iface, methods in ifaces.items():
        for name, n, off in methods:
            if off == offset and n == nargs:
                candidates.append((iface, name))
    if not candidates:
        return None
    prefer = None
    if global_va in DEVICE_GLOBALS:
        prefer = "IDirect3DDevice9"
    elif global_va in D3D9_GLOBALS:
        prefer = "IDirect3D9"
    elif global_va in SWAP_GLOBALS:
        prefer = "IDirect3DSwapChain9"
    elif global_va in EFFECT_GLOBALS:
        prefer = "ID3DXEffect"
    elif global_va in POOL_GLOBALS:
        prefer = "ID3DXEffectPool"
    if prefer:
        narrowed = [c for c in candidates if c[0] == prefer]
        if narrowed:
            candidates = narrowed
    names = {name for _, name in candidates}
    if names <= {"QueryInterface", "AddRef", "Release"} and len(names) == 1:
        return f"IUnknown::{next(iter(names))}", nargs, offset, obj_expr
    if len(candidates) == 1:
        iface, name = candidates[0]
        return f"{iface}::{name}", nargs, offset, obj_expr
    if caller in EFFECT_FUNCS:
        narrowed = [c for c in candidates if c[0] == "ID3DXEffect"]
        if len(narrowed) == 1:
            return f"{narrowed[0][0]}::{narrowed[0][1]}", nargs, offset, obj_expr
    if caller in TEXTURE_FUNCS:
        for want in ("IDirect3DTexture9", "IDirect3DSurface9", "IDirect3DCubeTexture9"):
            narrowed = [c for c in candidates if c[0] == want]
            if len(narrowed) == 1:
                return f"{narrowed[0][0]}::{narrowed[0][1]}", nargs, offset, obj_expr
    # Same method name on one iface family (texture vs cube LockRect differ in nargs).
    by_name = defaultdict(list)
    for iface, name in candidates:
        by_name[name].append(iface)
    if len(by_name) == 1:
        name = next(iter(by_name))
        ifaces_left = by_name[name]
        if "IDirect3DDevice9" in ifaces_left and global_va not in DEVICE_GLOBALS and caller not in EFFECT_FUNCS:
            rest = [i for i in ifaces_left if i != "IDirect3DDevice9"]
            if len(rest) == 1:
                return f"{rest[0]}::{name}", nargs, offset, obj_expr
        if len(ifaces_left) == 1:
            return f"{ifaces_left[0]}::{name}", nargs, offset, obj_expr
    return ("AMBIGUOUS:" + ",".join(f"{a}::{n}" for a, n in candidates), nargs, offset, obj_expr)


def classify_block(window, expr, caller, ifaces):
    """Basic-block pushes plus the slot load that still reaches the call.

    The linear window counts both arms of a branch, so a sibling call's
    pushes hide SetPixelShader at 0x004694F7 and SetSamplerState at
    0x004F59CA. Only a known device/effect/swap global is accepted.
    """
    called = expr.strip()
    if not re.fullmatch(r"\w+", called):
        return None
    block_at = 0
    label = None
    for index in range(len(window) - 1, -1, -1):
        text = window[index].strip()
        if text.startswith("L_"):
            label = text.split(":", 1)[0]
            block_at = index + 1
            break
        if text.startswith("goto ") or text.startswith("if "):
            block_at = index + 1
            break
    pushes = []
    slot_off = None
    for line in window[block_at:]:
        text = line.strip()
        pm = PUSH_RE.match(text)
        if pm:
            pushes.append(pm.group(1).strip())
        sm = SLOT_RE.match(text)
        if sm and sm.group(1) == called:
            slot_off = int(sm.group(3), 16)
    if slot_off is None and label:
        jump_at = None
        for index, line in enumerate(window[:block_at]):
            if label in line and "goto " in line:
                jump_at = index
        if jump_at is not None:
            for index in range(jump_at, -1, -1):
                text = window[index].strip()
                if "RECOMP_" in text:
                    break
                sm = SLOT_RE.match(text)
                if sm and sm.group(1) == called:
                    slot_off = int(sm.group(3), 16)
                    break
    if slot_off is None or not pushes:
        return None
    obj = pushes[-1].strip()
    if not re.fullmatch(r"\w+", obj):
        return None
    global_va = None
    obj_expr = obj
    for line in reversed(window):
        text = line.strip()
        sm = SLOT_RE.match(text)
        if sm and sm.group(1) == obj:
            continue
        am = ASSIGN_RE.match(text)
        if not am or am.group(1) != obj:
            continue
        obj_expr = am.group(2).strip()
        mem = re.fullmatch(r"MEM32\((0x[0-9A-F]+)\)", obj_expr)
        if mem:
            global_va = int(mem.group(1), 16)
        break
    known = DEVICE_GLOBALS | D3D9_GLOBALS | SWAP_GLOBALS | EFFECT_GLOBALS | POOL_GLOBALS
    if global_va not in known:
        return None
    nargs = len(pushes)
    candidates = []
    for iface, methods in ifaces.items():
        for name, n, off in methods:
            if off == slot_off and n == nargs:
                candidates.append((iface, name))
    prefer = None
    if global_va in DEVICE_GLOBALS:
        prefer = "IDirect3DDevice9"
    elif global_va in D3D9_GLOBALS:
        prefer = "IDirect3D9"
    elif global_va in SWAP_GLOBALS:
        prefer = "IDirect3DSwapChain9"
    elif global_va in EFFECT_GLOBALS:
        prefer = "ID3DXEffect"
    elif global_va in POOL_GLOBALS:
        prefer = "ID3DXEffectPool"
    if prefer:
        narrowed = [c for c in candidates if c[0] == prefer]
        if narrowed:
            candidates = narrowed
    if caller in EFFECT_FUNCS:
        narrowed = [c for c in candidates if c[0] == "ID3DXEffect"]
        if len(narrowed) == 1:
            candidates = narrowed
    if len(candidates) != 1:
        return None
    iface, name = candidates[0]
    return f"{iface}::{name}", nargs, slot_off, obj_expr


def main():
    keep, spec_replace = spec_keep()
    missing = REPLACE - spec_replace
    if missing:
        print("spec REPLACE set differs", [hex(x) for x in missing], file=sys.stderr)
    ifaces = parse_methods()
    info = analyze_pe(str(ROOT / "decoded_original" / "griefsyndrome-jp.exe"))
    iat = build_iat_map(info)
    functions = load_functions()
    site_count = Counter()
    rows = []
    for addr, lines, filename in functions:
        save_lines = prologue_save_lines(lines)
        for index, line in enumerate(lines):
            m = ICALL_RE.search(line)
            if not m:
                continue
            site = int(m.group(2), 16)
            site_count[site] += 1
            if addr not in keep and addr not in REPLACE:
                continue
            win_base = max(0, index - 40)
            window = [ln.strip() for ln in lines[win_base:index]]
            expr = m.group(1).strip()
            kind = "keep" if addr in keep else "replace"
            mem = re.fullmatch(r"MEM32\((0x[0-9A-F]+)\)", expr)
            record = {
                "site": site, "caller": addr, "expr": expr, "kind": kind,
                "file": filename, "what": None, "nargs": None, "note": "",
            }
            if mem:
                slot = int(mem.group(1), 16)
                dll, name = iat.get(slot, ("?", "?"))
                record["what"] = f"{dll}::{name}"
                record["note"] = "import"
                if name.startswith(MATH_PREFIXES) or name.startswith("D3DXSH"):
                    record["cls"] = "math"
                elif name in D3DX_NARGS or (name.startswith("D3DX") and not name.startswith(MATH_PREFIXES)):
                    record["cls"] = "d3dx"
                    record["nargs"] = D3DX_NARGS.get(name, 0)
                else:
                    record["cls"] = "iat"
            else:
                got = classify_vcall(window, expr, addr, ifaces, win_base, save_lines)
                if got is None:
                    got = classify_block(window, expr, addr, ifaces)
                if got is None:
                    record["cls"] = "game"
                else:
                    what, nargs, offset, obj = got
                    record["what"] = what
                    record["nargs"] = nargs
                    record["note"] = f"+0x{offset:X} this={obj}"
                    record["cls"] = "ambiguous" if what.startswith("AMBIGUOUS") else "d3d"
            rows.append(record)

    direct_counts = Counter()
    call_re = re.compile(r"RECOMP_CALL\((?:sub_|gsr_h_)([0-9A-F]{8})\);")
    for addr, lines, _filename in functions:
        for line in lines:
            m = call_re.search(line)
            if m:
                direct_counts[int(m.group(1), 16)] += 1

    hooked = []
    for row in rows:
        if row["kind"] != "keep":
            row["hook"] = False
            continue
        if row["cls"] not in ("d3d", "d3dx"):
            row["hook"] = False
            continue
        if row["cls"] == "d3dx" and not row["nargs"]:
            row["hook"] = False
            row["cls"] = "d3dx-unknown"
            continue
        row["hook"] = True
        hooked.append(row)

    # One row per site (a KEEP function can theoretically list it once).
    by_site = {}
    for row in hooked:
        by_site[row["site"]] = row

    # pre_pushes has no branch stop, so both string arms at 0x46957A/0x469581
    # plus `this` make nargs 3 and the only device candidate is
    # CreateAdditionalSwapChain. The call pushes 2. Do not change pre_pushes.
    fix = by_site.get(0x00469587)
    if fix is not None:
        fix["what"] = "ID3DXEffect::GetTechniqueByName"
        fix["nargs"] = 2
        fix["note"] = "+0x34 this=effect"
        fix["cls"] = "d3d"

    def hook_name(site):
        return f"gsr_v_{site:08X}"

    def emit_call(row):
        what = row["what"]
        if what.startswith("ID3DXEffect::"):
            methods = ifaces["ID3DXEffect"]
            meth = what.split("::", 1)[1]
            for index, (name, _n, _off) in enumerate(methods):
                if name == meth:
                    return f"gsr_fx_slot({index}, {row['nargs']})"
        fn = SPECIAL.get(what)
        if fn == "gsr_pop_ok_named":
            return f'gsr_pop_ok({row["nargs"]}, "{what}")'
        if fn:
            return f"{fn}()"
        return f'gsr_pop_ok({row["nargs"]}, "{what}")'

    OUT_HOOKS.write_text(render_hooks(by_site, direct_counts, hook_name), encoding="utf-8")
    OUT_VCALLS.write_text(render_vcalls(by_site, hook_name, emit_call), encoding="utf-8")
    OUT_POISON.write_text(render_poison(ifaces), encoding="utf-8")
    OUT_MD.write_text(render_md(rows, by_site, direct_counts, site_count, keep), encoding="utf-8")
    n_hook = len(by_site)
    n_trap = sum(1 for r in rows if r["kind"] == "keep" and r["cls"] in ("d3d", "d3dx") and not r["hook"])
    n_nc = sum(1 for r in rows if r["kind"] == "keep" and r["cls"] in ("ambiguous", "d3dx-unknown", "game") and r["cls"] != "game")
    n_game = sum(1 for r in rows if r["kind"] == "keep" and r["cls"] == "game")
    print(f"hooks {n_hook} trapped {n_trap} ambiguous {n_nc} game-left {n_game} direct { {hex(k): direct_counts[k] for k in sorted(REPLACE)} }")


def render_hooks(by_site, direct_counts, hook_name):
    lines = [
        '"""S2a gsr call-site table. Generated by tools/gsr_sites.py."""',
        "",
        "# site_va: (hook_name, iface::method, caller function VA)",
        "VCALL_HOOKS = {",
    ]
    for site in sorted(by_site):
        row = by_site[site]
        lines.append(
            f'    0x{site:08X}: ("{hook_name(site)}", "{row["what"]}", "0x{row["caller"]:08X}"),'
        )
    lines += ["}", "", "# va: (hook_name, call-site count the lifter must match)", "DIRECT_HOOKS = {"]
    for va in sorted(REPLACE):
        lines.append(f'    0x{va:08X}: ("gsr_h_{va:08X}", {direct_counts[va]}),')
    lines += ["}", ""]
    return "\n".join(lines)


def render_vcalls(by_site, hook_name, emit_call):
    lines = [
        "/* Generated by tools/gsr_sites.py. One stub per hooked indirect site. */",
        '#include "gsr_glue.h"',
        "",
    ]
    for site in sorted(by_site):
        row = by_site[site]
        lines.append(f"void {hook_name(site)}(void) {{ {emit_call(row)}; }}")
    lines.append("")
    return "\n".join(lines)


def render_poison(ifaces):
    ifaces = dict(ifaces)
    ifaces.setdefault("IDirect3DPixelShader9", [("QueryInterface", 3, 0), ("AddRef", 1, 4),
        ("Release", 1, 8), ("GetDevice", 2, 12), ("GetFunction", 3, 16)])
    order = [name for name in IFACE_ID if name in ifaces]
    lines = [
        "/* Generated by tools/gsr_sites.py. One poison slot per COM method. */",
        '#include "gsr_glue.h"',
        "",
        "static uint32_t poison_vt[16];",
        "",
    ]
    builders = []
    for iface in order:
        iid = IFACE_ID[iface]
        tag = iface.replace("IDirect3D", "D").replace("ID3DX", "X")
        slots = []
        for index, (name, nargs, off) in enumerate(ifaces[iface]):
            fn = f"p_{iid}_{index}"
            lines.append(
                f"static void {fn}(void) {{ gsr_trap({iid}, 0x{off:X}, {nargs}, __builtin_return_address(0)); }}"
            )
            slots.append(fn)
        arr = ", ".join(slots)
        builders.append(f"    static const void_fn s{iid}[] = {{ {arr} }};")
        if iid == 11:
            builders.append("    poison_vt[11] = gsr_pixel_shader_vtable();")
        else:
            builders.append(f"    poison_vt[{iid}] = gsr_build_vtable(\"{iface}\", s{iid}, {len(slots)});")
    lines += ["", "void gsr_poison_init(void) {", "    static int once;", "    if (once) return;", "    once = 1;"]
    lines += builders
    lines += ["}", "", "uint32_t gsr_poison_vtable(int iface) { gsr_poison_init(); return poison_vt[iface]; }", ""]
    return "\n".join(lines)


def render_md(rows, by_site, direct_counts, site_count, keep):
    hooked = len(by_site)
    trap_rows = [r for r in rows if r["kind"] == "keep" and r["cls"] in ("d3d", "d3dx") and not r.get("hook")]
    amb = [r for r in rows if r["kind"] == "keep" and r["cls"] in ("ambiguous", "d3dx-unknown")]
    game = [r for r in rows if r["kind"] == "keep" and r["cls"] == "game"]
    iat = [r for r in rows if r["kind"] == "keep" and r["cls"] == "iat"]
    math = [r for r in rows if r["kind"] == "keep" and r["cls"] == "math"]
    lines = [
        "# gsr sites",
        "",
        f"KEEP functions scanned: {len(keep)}.",
        f"Hooked vcall/import sites: {hooked}.",
        f"Classified D3D/D3DX in KEEP functions but not hooked (unknown nargs): {len(trap_rows)}.",
        f"Not classified (ambiguous): {len(amb)}.",
        f"Game virtual / non-COM indirect calls left lifted: {len(game)}.",
        f"Non-D3D imports left lifted: {len(iat)}. D3DX math left on the existing shims: {len(math)}.",
        "",
        "## Direct hooks",
        "",
        "| VA | hook | call sites |",
        "|---|---|---|",
    ]
    for va in sorted(REPLACE):
        lines.append(f"| 0x{va:08X} | gsr_h_{va:08X} | {direct_counts[va]} |")
    lines += ["", "## Hooked sites", "", "| site | caller | method | nargs |", "|---|---|---|---|"]
    for site in sorted(by_site):
        row = by_site[site]
        lines.append(f"| 0x{site:08X} | 0x{row['caller']:08X} | {row['what']} | {row['nargs']} |")
    lines += ["", "## Classified but not hooked", ""]
    if not trap_rows:
        lines.append("None.")
    else:
        lines += ["| site | caller | method | copies |", "|---|---|---|---|"]
        for row in trap_rows:
            lines.append(
                f"| 0x{row['site']:08X} | 0x{row['caller']:08X} | {row['what']} | {site_count[row['site']]} |"
            )
    lines += ["", "## Not classified", ""]
    if not amb:
        lines.append("None.")
    else:
        lines += ["| site | caller | detail |", "|---|---|---|"]
        for row in amb:
            lines.append(f"| 0x{row['site']:08X} | 0x{row['caller']:08X} | {row['what']} {row['expr']} |")
    lines += ["", "## REPLACE immediates outside the function", ""]
    lines += replace_immediate_lines()
    return "\n".join(lines) + "\n"


def replace_immediate_lines():
    """Addresses of REPLACE functions that still enter sub_<VA>.

    Direct RECOMP_CALL(sub_<VA>) sites are rewritten by the lifter. The dispatch
    row and any other immediate stay on sub_<VA>, so an indirect call or
    void_resolve of that VA runs the legacy body.
    """
    hits = []
    roots = [GEN, ROOT / "generated", ROOT / "app" / "native"]
    seen = set()
    patterns = []
    for va in sorted(REPLACE):
        patterns.append((va, re.compile(rf"0x0*{va:X}u?\b", re.IGNORECASE)))
    files = []
    for root in roots:
        if not root.exists():
            continue
        files.extend(root.rglob("*.c"))
        files.extend(root.rglob("*.h"))
    for path in files:
        key = str(path.resolve())
        if key in seen:
            continue
        seen.add(key)
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        rel = path.relative_to(ROOT).as_posix()
        lines = text.splitlines()
        in_fn = None
        for lineno, line in enumerate(lines, 1):
            m = FN_RE.match(line)
            if m:
                in_fn = int(m.group(2), 16)
            elif line.startswith("void ") or line.startswith("recomp_func_t "):
                in_fn = None
            for va, pat in patterns:
                if not pat.search(line):
                    continue
                if in_fn == va:
                    continue
                if re.search(rf"RECOMP_CALL\(sub_{va:08X}\)", line):
                    continue
                kind = "dispatch" if "sub_" in line and "{" in line else "immediate"
                hits.append(f"- 0x{va:08X} {kind} {rel}:{lineno}: {line.strip()[:160]}")
    if not hits:
        return ["None.", ""]
    return hits + [""]


if __name__ == "__main__":
    main()
