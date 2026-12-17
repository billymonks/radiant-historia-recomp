#!/usr/bin/env python3
"""Makes port/sdl2/vk_spv.h, the Vulkan renderer's shaders, from the GLSL strings in
port/sdl2/gl_gpu.c. Uniforms become a std140 block at binding 0 (also written as a C struct,
VkU_<pass>), samplers take the bindings from 1 on, and multisampled passes read gl_SampleID.

    python tools/vk_shaders.py            # needs glslc (the Vulkan SDK's, or on the path)

The header is in the repository, so a build does not need this.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GL = os.path.join(ROOT, "port", "sdl2", "gl_gpu.c")
FSR = os.path.join(ROOT, "port", "third_party", "fsr1")
OUT = os.path.join(ROOT, "port", "sdl2", "vk_spv.h")
OUT_DX = os.path.join(os.path.dirname(OUT), "dx_dxbc.h")

PRESENT_VS = """uniform vec4 uRect;  /* x, y, w, h in clip space, y down */
uniform vec4 uTint;
uniform int uFlip;   /* the texture's row 0 is the picture's bottom */
out vec2 vUv;
void main() {
    vec2 c = vec2(gl_VertexID & 1, gl_VertexID >> 1);
    vUv = vec2(c.x, uFlip != 0 ? 1.0 - c.y : c.y);
    gl_Position = vec4(uRect.xy + c * uRect.zw, 0.0, 1.0);
}
"""
PRESENT_FS = """uniform sampler2D uTex;
uniform vec4 uRect;
uniform vec4 uTint;
uniform int uFlip;
in vec2 vUv;
out vec4 oColor;
void main() { oColor = vec4(texture(uTex, vUv).rgb, 1.0) * uTint; }
"""
# a 2 x 2 box of the level above (the screens' mipmaps, for downsampling)
MIP_FS = """uniform sampler2D uTex;
out vec4 oColor;
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy) * 2;
    oColor = (texelFetch(uTex, p, 0) + texelFetch(uTex, p + ivec2(1, 0), 0) + texelFetch(uTex, p + ivec2(0, 1), 0) +
              texelFetch(uTex, p + ivec2(1, 1), 0)) * 0.25;
}
"""


# Corrects the alpha of FSR 3 / 4's picture (uFsr, size uOut) with the coverage of the picture it
# was made from (uColor, size uSize, offset by uJitter), and removes the rear plane's color (uClear)
# that FSR mixed in.
MERGE_FS = """uniform sampler2D uFsr;
uniform sampler2D uColor;
uniform ivec2 uSize;
uniform ivec2 uOut;
uniform vec2 uJitter;
uniform vec3 uClear;
layout(location = 0) out vec4 oColor;
layout(location = 1) out vec4 oCov;
void main() {
    ivec2 ip = ivec2(gl_FragCoord.xy);
    vec3 c = texelFetch(uFsr, ip, 0).rgb;
    vec2 sp = (vec2(ip) + 0.5) * vec2(uSize) / vec2(uOut) + uJitter - 0.5;
    ivec2 f = ivec2(floor(sp));
    vec2 w = sp - vec2(f);
    float k = 0.0, amax = 0.0;
    for (int j = 0; j < 4; j++) {
        ivec2 q = clamp(f + ivec2(j & 1, j >> 1), ivec2(0), uSize - 1);
        float a = texelFetch(uColor, q, 0).a;
        float wj = ((j & 1) != 0 ? w.x : 1.0 - w.x) * ((j >> 1) != 0 ? w.y : 1.0 - w.y);
        if (a > 0.0) k += wj;
        amax = max(amax, a);
    }
    if (k <= 0.004) { oColor = vec4(0.0); oCov = vec4(0.0); return; }
    float an = texelFetch(uColor, clamp(ivec2(floor(sp + 0.5)), ivec2(0), uSize - 1), 0).a;
    if (an <= 0.0) an = amax;
    if (k < 0.999) c = clamp((c - (1.0 - k) * uClear) / k, 0.0, 1.0);
    oColor = vec4(c, an);
    oCov = vec4(k);
}
"""


def motion_variant(vs, fs):
    """The polygon shaders drawing motion. The output is where each pixel was in the previous picture, less
    where it is now (in image pixels, x to the right, y upward from the picture's bottom), and (uAttr.x)
    how far the upscaler should distrust the history there. Depth and alpha tests are the polygon shaders'
    own, so the same pixels are drawn."""
    assert "in vec2 aTc;" in vs and "void main()" in vs and "void main()" in fs
    i = vs.index("\n", vs.index("in vec2 aTc;")) + 1
    vs = vs[:i] + "in vec2 aPrev;\nnoperspective out vec2 vMv;\n" + vs[i:]
    vs = vs.replace("void main()", "void polyMain()")
    vs += "void main() { polyMain(); vMv = (aPrev - aPos) * vec2(1.0, -1.0); }\n"
    for o in ("layout(location = 0) out vec4 oColor;", "layout(location = 1) out vec4 oAttr;"):
        assert o in fs
        fs = fs.replace(o, o.split("out ")[1])
    i = fs.index("void main()")
    fs = (fs[:i] + "noperspective in vec2 vMv;\nlayout(location = 0) out vec4 oMv;\n"
          "layout(location = 1) out vec4 oReact;\n" + fs[i:].replace("void main()", "void polyMain()"))
    fs += "void main() { polyMain(); oMv = vec4(vMv, 0.0, 0.0); oReact = vec4(uAttr.x); }\n"
    return vs, fs


def c_strings(src):
    """name -> text of every `static const char kName[] = "..." "...";` in a C file"""
    out = {}
    for m in re.finditer(r"static const char (k\w+)\[\] =(.*?);\n", src, re.S):
        body = re.sub(r"/\*.*?\*/", "", m.group(2), flags=re.S)
        text = ""
        for lit in re.finditer(r'"((?:[^"\\]|\\.)*)"', body):
            text += lit.group(1).replace("\\n", "\n").replace('\\"', '"').replace("\\\\", "\\")
        out[m.group(1)] = text
    return out


SIZES = {"float": (4, 4, "float", 1), "int": (4, 4, "int", 1), "vec2": (8, 8, "float", 2), "ivec2": (8, 8, "int", 2),
         "vec3": (12, 16, "float", 3), "ivec3": (12, 16, "int", 3), "vec4": (16, 16, "float", 4),
         "ivec4": (16, 16, "int", 4)}
UNIFORM = re.compile(r"^[ \t]*uniform[ \t]+(\w+)[ \t]+([^;]+);[^\n]*\n", re.M)


class Pass:
    def __init__(self, name):
        self.name = name
        self.uniforms = []   # (type, name, count), in the order they come
        self.samplers = []   # (type, name)

    def take(self, text):
        """Returns the stage's text without its uniforms, which are recorded."""
        def repl(m):
            ty = m.group(1)
            for decl in m.group(2).split(","):
                am = re.match(r"\s*(\w+)\s*(?:\[(\d+)\])?\s*$", decl)
                nm, cnt = am.group(1), int(am.group(2) or 0)
                if "sampler" in ty:
                    if (ty, nm) not in self.samplers:
                        assert all(n != nm for _, n in self.samplers) or ty.endswith("MS") or True
                        if nm not in [n for _, n in self.samplers]:
                            self.samplers.append((ty, nm))
                elif nm == "uSample":
                    pass
                elif (ty, nm, cnt) not in self.uniforms:
                    self.uniforms.append((ty, nm, cnt))
            return ""
        return UNIFORM.sub(repl, text)

    def block(self):
        if not self.uniforms:
            return ""
        s = "layout(std140, set = 0, binding = 0) uniform U {\n"
        for ty, nm, cnt in self.uniforms:
            s += "    %s %s%s;\n" % (ty, nm, "[%d]" % cnt if cnt else "")
        return s + "};\n"

    def sampler_decls(self, text, ms):
        s = ""
        for i, (ty, nm) in enumerate(self.samplers):
            if not re.search(r"\b%s\b" % nm, text):
                continue
            if ms and ty == "sampler2D" and self.ms_names and nm in self.ms_names:
                ty = "sampler2DMS"
            s += "layout(set = 0, binding = %d) uniform %s %s;\n" % (i + 1, ty, nm)
        return s

    def c_struct(self):
        """The block as a C struct, std140"""
        if not self.uniforms:
            return ""
        s = "typedef struct VkU_%s {\n" % self.name
        off = 0
        npad = 0
        for ty, nm, cnt in self.uniforms:
            size, align, cty, n = SIZES[ty]
            if cnt:
                align = 16
                stride = (size + 15) // 16 * 16
            pad = (-off) % align
            if pad:
                s += "    int pad%d[%d];\n" % (npad, pad // 4)
                npad += 1
                off += pad
            if cnt:
                s += "    %s %s[%d][%d];\n" % (cty, nm, cnt, stride // 4)
                off += stride * cnt
            else:
                s += "    %s %s%s;\n" % (cty, nm, "[%d]" % n if n > 1 else "")
                off += size
        pad = (-off) % 16
        if pad:
            s += "    int pad%d[%d];\n" % (npad, pad // 4)
        return s + "} VkU_%s;\n" % self.name


def stage(p, text, kind, ms=False, defines=""):
    """A stage's Vulkan GLSL from its OpenGL text (uniforms already taken out by p.take)"""
    locs = {}

    def vary(m):
        q, rest = m.group(1), m.group(2)
        nm = re.search(r"(\w+)\s*;", rest).group(1)
        if nm not in p.varyings:
            p.varyings.append(nm)
        return "layout(location = %d) %s %s" % (p.varyings.index(nm), q, rest)

    io_in = "in" if kind == "frag" else "out"
    text = re.sub(r"^((?:noperspective[ \t]+)?%s)[ \t]+(\w+[ \t]+v\w+[ \t]*;)" % io_in, vary, text, flags=re.M)
    if kind == "vert":
        n = [0]

        def attr(m):
            n[0] += 1
            return "layout(location = %d) in %s" % (n[0] - 1, m.group(1))
        text = re.sub(r"^in[ \t]+(\w+[ \t]+a\w+[ \t]*;)", attr, text, flags=re.M)
        text = text.replace("gl_VertexID", "gl_VertexIndex")
    else:
        text = re.sub(r"^out vec4 oColor;", "layout(location = 0) out vec4 oColor;", text, flags=re.M)
    head = "#version 450\n" + defines
    if ms:
        head += "#define MS 1\n#define uSample gl_SampleID\n"
    return head + p.block() + p.sampler_decls(text, ms) + text


def glslc():
    exe = shutil.which("glslc")
    if exe:
        return exe
    sdk = os.environ.get("VULKAN_SDK")
    if sdk:
        for sub in ("Bin", "bin"):
            cand = os.path.join(sdk, sub, "glslc.exe" if os.name == "nt" else "glslc")
            if os.path.exists(cand):
                return cand
    sys.exit("glslc not found (install the Vulkan SDK)")


def sdk_tool(name):
    exe = shutil.which(name)
    if exe:
        return exe
    sdk = os.environ.get("VULKAN_SDK")
    if sdk:
        for sub_ in ("Bin", "bin"):
            cand = os.path.join(sdk, sub_, name + (".exe" if os.name == "nt" else ""))
            if os.path.exists(cand):
                return cand
    return None


def fxc():
    exe = shutil.which("fxc")
    if exe:
        return exe
    kits = os.path.join(os.environ.get("ProgramFiles(x86)", "C:/Program Files (x86)"), "Windows Kits", "10", "bin")
    if os.path.isdir(kits):
        for ver in sorted(os.listdir(kits), reverse=True):
            cand = os.path.join(kits, ver, "x64", "fxc.exe")
            if os.path.exists(cand):
                return cand
    return None


DX = {"glslc": None, "cross": None, "fxc": None, "blobs": []}


def compile_dx(tmp, name, kind, text):
    """The shader as Direct3D bytecode: SPIR-V to HLSL (spirv-cross) to fxc, for the oldest shader model that
    takes it. The SPIR-V is not optimised, so that the HLSL keeps the shader's structure. The vertex stage's
    y is flipped, so that a picture's rows lie in a Direct3D texture as they do in a Vulkan image."""
    if not DX["cross"] or not DX["fxc"]:
        return
    src = os.path.join(tmp, name + ".dx." + kind)
    with open(src, "w", newline="\n") as f:
        f.write(text)
    spv, hlsl, cso = src + ".spv", src + ".hlsl", src + ".cso"
    r = subprocess.run([DX["glslc"], "--target-env=vulkan1.2", "-O0", "-fshader-stage=" + kind, src, "-o", spv],
                       capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit("shader %s: %s" % (name, r.stdout + r.stderr))
    err = ""
    for model in ("40", "41", "50"):
        cmd = [DX["cross"], spv, "--hlsl", "--shader-model", model, "--output", hlsl]
        if kind == "vert":
            cmd.append("--flip-vert-y")
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            err = r.stdout + r.stderr
            continue
        prof = ("vs_" if kind == "vert" else "ps_") + ("4_0" if model == "40" else "4_1" if model == "41" else "5_0")
        r = subprocess.run([DX["fxc"], "/nologo", "/T", prof, "/E", "main", "/O2", "/Fo", cso, hlsl],
                           capture_output=True, text=True)
        if r.returncode == 0:
            DX["blobs"].append((name + ("_vs" if kind == "vert" else "_fs"), open(cso, "rb").read(), model))
            return
        err = r.stdout + r.stderr
    sys.exit("shader %s does not compile for Direct3D (%s):\n%s" % (name, hlsl, err))


def compile_(exe, tmp, name, kind, text):
    compile_dx(tmp, name, kind, text)
    src = os.path.join(tmp, name + "." + kind)
    with open(src, "w", newline="\n") as f:
        f.write(text)
    spv = src + ".spv"
    r = subprocess.run([exe, "--target-env=vulkan1.2", "-O", "-fshader-stage=" + kind, src, "-o", spv],
                       capture_output=True, text=True)
    if r.returncode != 0:
        sys.stderr.write(r.stdout + r.stderr)
        sys.exit("shader %s does not compile (its text: %s)" % (name, src))
    data = open(spv, "rb").read()
    return [int.from_bytes(data[i:i + 4], "little") for i in range(0, len(data), 4)]


def main():
    k = c_strings(open(GL, encoding="utf-8").read())
    ffx_a = open(os.path.join(FSR, "ffx_a.h"), encoding="utf-8").read()
    ffx_fsr1 = open(os.path.join(FSR, "ffx_fsr1.h"), encoding="utf-8").read()
    fsr_head = "#define A_GPU 1\n#define A_GLSL 1\n#define A_SKIP_EXT 1\n"
    quad = k["kQuadVs"]
    # name: (vertex text, fragment text, multisampled variant, text before the block)
    passes = [
        ("poly", k["kPolyVs"], k["kPolyFs"], False),
        ("clearimg", quad, k["kClearImageFs"], False),
        ("stencil", quad, k["kAlphaStencilFs"], True),
        ("post", quad, k["kPostFs"], True),
        ("resolve", quad, k["kResolveFs"], False),
        ("fxaa", quad, k["kFxaaFs"], False),
        ("easu", quad, k["kEasuPre"] + "\x00" + k["kEasuMain"], False),
        ("rcas", quad, k["kRcasPre"] + "\x00" + k["kRcasMain"], False),
        ("compose", quad, k["kComposeFs"], False),
        ("present", PRESENT_VS, PRESENT_FS, False),
        ("mip", quad, MIP_FS, False),
        ("tmerge", quad, MERGE_FS, False),
    ]
    exe = glslc()
    DX["glslc"], DX["cross"], DX["fxc"] = exe, sdk_tool("spirv-cross"), fxc()
    if not DX["cross"] or not DX["fxc"]:
        print("spirv-cross or fxc not found: %s is left as it is" % os.path.relpath(OUT_DX, ROOT))
    tmp = tempfile.mkdtemp(prefix="vkshaders")
    out = ["/* Made by tools/vk_shaders.py from port/sdl2/gl_gpu.c's shaders: do not edit. */",
           "#ifndef PORT_SDL2_VK_SPV_H", "#define PORT_SDL2_VK_SPV_H", "", "#include <stdint.h>", ""]
    blobs = []
    for name, vs, fs, has_ms in passes:
        p = Pass(name)
        p.varyings = []
        p.ms_names = None
        # MSAA's variants declare their samplers twice (#ifdef MS): the names are what counts
        if has_ms:
            p.ms_names = set(re.findall(r"uniform sampler2DMS (\w+);", fs))
            fs = re.sub(r"#ifdef MS\n(?:uniform [^\n]*\n)*#define FETCH[^\n]*\n#else\n((?:uniform [^\n]*\n)*)#define FETCH[^\n]*\n#endif\n",
                        lambda m: m.group(1) + "#ifdef MS\n#define FETCH(t, q) texelFetch(t, q, uSample)\n#else\n"
                        "#define FETCH(t, q) texelFetch(t, q, 0)\n#endif\n", fs)
        vs_t, fs_t = p.take(vs), p.take(fs)
        if name in ("easu", "rcas"):
            pre, main_ = fs_t.split("\x00")
            m = re.match(r"(#define \w+ 1\n)", pre)
            # the pass's define, the block and samplers, and AMD's headers around the callbacks
            body = pre[m.end():]
            fs_full = stage(p, "\x01", "frag", defines=fsr_head + m.group(1))
            decl = re.sub(r"^layout\(location = \d+\) out[^\n]*\n", "", "", flags=re.M)
            fs_text = fs_full.replace("\x01", ffx_a + "\n" + re.sub(
                r"^out vec4 oColor;", "layout(location = 0) out vec4 oColor;", body, flags=re.M) + ffx_fsr1 + "\n" + main_)
            # the samplers: declared from the whole text
            fs_text = fs_text.replace(p.sampler_decls("", False), "")
            head_end = fs_text.index(ffx_a)
            fs_text = fs_text[:head_end] + p.sampler_decls(body + main_, False) + fs_text[head_end:]
        else:
            fs_text = stage(p, fs_t, "frag")
        vs_text = stage(p, vs_t, "vert")
        out.append(p.c_struct())
        if p.samplers:
            out.append("/* %s: %s */" % (name, ", ".join("binding %d %s" % (i + 1, nm) for i, (_, nm) in enumerate(p.samplers))))
        blobs.append((name + "_vs", compile_(exe, tmp, name, "vert", vs_text)))
        blobs.append((name + "_fs", compile_(exe, tmp, name, "frag", fs_text)))
        if has_ms:
            blobs.append((name + "_ms_fs", compile_(exe, tmp, name + "_ms", "frag", stage(p, fs_t, "frag", ms=True))))
        if name == "poly":
            mvs, mfs = motion_variant(vs, fs)
            mfs_text = stage(p, p.take(mfs), "frag")
            blobs.append(("polymv_vs", compile_(exe, tmp, "polymv", "vert", stage(p, p.take(mvs), "vert"))))
            blobs.append(("polymv_fs", compile_(exe, tmp, "polymv", "frag", mfs_text)))
    out.append("")
    for nm, words in blobs:
        out.append("static const uint32_t kSpv_%s[%d] = {" % (nm, len(words)))
        for i in range(0, len(words), 12):
            out.append("    " + ",".join("0x%X" % w for w in words[i:i + 12]) + ",")
        out.append("};")
    out += ["", "#endif /* PORT_SDL2_VK_SPV_H */", ""]
    with open(OUT, "w", newline="\n") as f:
        f.write("\n".join(out))
    if DX["blobs"]:
        dx = ["/* Made by tools/vk_shaders.py: vk_spv.h's shaders as Direct3D 11 bytecode (through",
              " * spirv-cross and fxc). Do not edit. */",
              "#ifndef PORT_SDL2_DX_DXBC_H", "#define PORT_SDL2_DX_DXBC_H", ""]
        for nm, data, model in DX["blobs"]:
            dx.append("static const unsigned char kDx_%s[%d] = { /* shader model %s.%s */" % (nm, len(data), model[0], model[1]))
            for i in range(0, len(data), 24):
                dx.append("    " + ",".join("%d" % b for b in data[i:i + 24]) + ",")
            dx.append("};")
        dx += ["", "/* by the SPIR-V it was made from; model: 40, 41 or 50 */",
               "static const struct { const void *spv; unsigned spvSize; const unsigned char *code; unsigned size; int model; } kDxShaders[] = {"]
        for nm, data, model in DX["blobs"]:
            dx.append("    { kSpv_%s, sizeof kSpv_%s, kDx_%s, %d, %s }," % (nm, nm, nm, len(data), model))
        dx += ["};", "", "#endif /* PORT_SDL2_DX_DXBC_H */", ""]
        with open(OUT_DX, "w", newline="\n") as f:
            f.write("\n".join(dx))
        print("%s: %d shaders" % (os.path.relpath(OUT_DX, ROOT), len(DX["blobs"])))
    shutil.rmtree(tmp, ignore_errors=True)
    print("%s: %d shaders" % (os.path.relpath(OUT, ROOT), len(blobs)))


if __name__ == "__main__":
    main()
