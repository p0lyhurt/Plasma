"""Translate the WaveSet7 shader subset from its original D3D9 source."""

import re
import sys
from pathlib import Path


PRELUDE = """\
cbuffer WaveConstants : register(b1)
{
    float4 c[64];
    float4 fogColor;
    float4 alphaTest;
};
struct VertexInput
{
    float3 position : POSITION;
    float4 color : COLOR;
    float3 normal : NORMAL;
    float3 uv[8] : TEXCOORD0;
};
struct WaveFragment
{
    float4 position : SV_Position;
    float4 diffuse : COLOR0;
    float4 specular : COLOR1;
    float4 uv[4] : TEXCOORD0;
    float fog : TEXCOORD4;
};
Texture2D maps[4] : register(t0);
TextureCube environment : register(t7);
SamplerState samplers[4] : register(s0);

// D3D9 takes the three basis rows and the eye vector from stages 1 to 3.
float4 SampleReflection(WaveFragment input, float3 bump)
{
    float3 normal = float3(dot(input.uv[1].xyz, bump), dot(input.uv[2].xyz, bump),
                           dot(input.uv[3].xyz, bump));
    float3 eye = float3(input.uv[1].w, input.uv[2].w, input.uv[3].w);
    normal *= rsqrt(max(dot(normal, normal), 1e-10));
    return environment.Sample(samplers[3], reflect(-eye, normal));
}
"""

VERTEX_REGISTERS = {
    "v0": "float4(input.position, 1)",
    "v3": "float4(input.normal, 1)",
    "v5": "input.color.bgra",
    **{f"v{i + 7}": f"float4(input.uv[{i}], 1)" for i in range(3)},
}
VERTEX_OUTPUTS = {
    "oPos": "output.position",
    "oD0": "output.diffuse",
    "oD1": "output.specular",
    "oFog": "output.fog",
    **{f"oT{i}": f"output.uv[{i}]" for i in range(4)},
}
MASKS = str.maketrans("rgba", "xyzw")


def source(token, registers):
    if token.startswith("1-"):
        return f"(1 - {source(token[2:], registers)})"
    if token.startswith("-"):
        return f"(-{source(token[1:], registers)})"
    if token.endswith("_bx2"):
        return f"({source(token[:-4], registers)} * 2 - 1)"
    if token.endswith("_bias"):
        return f"({source(token[:-5], registers)} - 0.5)"
    name, _, mask = token.partition(".")
    value = registers.get(name)
    if value is None:
        if re.fullmatch(r"c\d+", name) and int(name[1:]) < 64:
            value = f"c[{name[1:]}]"
        elif re.fullmatch(r"r(?:[0-9]|1[01])|t[0-3]", name):
            value = name
        else:
            raise ValueError(f"unknown source {token}")
    mask = mask.translate(MASKS)
    return f"({value}).{mask.ljust(4, mask[-1])}" if mask else value


def arithmetic(op, operands, registers):
    args = [source(arg, registers) for arg in operands]
    if op in ("m4x3", "m4x4"):
        count = int(op[-1])
        first = int(operands[1][1:])
        return f"float{count}(" + ", ".join(
            f"dot({args[0]}, c[{first + i}])" for i in range(count)
        ) + ")", "xyzw"[:count]
    a, b, d = (args + [""] * 3)[:3]
    expressions = {
        "mov": a,
        "add": f"{a} + {b}",
        "sub": f"{a} - {b}",
        "mul": f"{a} * {b}",
        "mad": f"{a} * {b} + {d}",
        "min": f"min({a}, {b})",
        "max": f"max({a}, {b})",
        "dp3": f"dot(({a}).xyz, ({b}).xyz)",
        "dp4": f"dot({a}, {b})",
        "rcp": f"rcp(({a}).x)",
        "rsq": f"rsqrt(abs(({a}).x))",
        "lrp": f"lerp({d}, {b}, {a})",
    }
    if op == "expp":
        # The authored programs only read y, the fractional part of x.
        return f"frac(({a}).x)", "y"
    if op not in expressions:
        raise ValueError(f"unsupported instruction {op}")
    width = "" if op in ("dp3", "dp4", "rcp", "rsq") else "xyzw"
    return expressions[op], width


def translate(path):
    vertex = path.stem.startswith("vs_")
    registers = dict(VERTEX_REGISTERS if vertex else {"v0": "input.diffuse", "v1": "input.specular"})
    if vertex:
        lines = [f"WaveFragment {path.stem}(VertexInput input)", "{",
                 "    WaveFragment output = (WaveFragment)0;"]
    else:
        lines = [f"float4 {path.stem}(WaveFragment input) : SV_Target", "{"]
    temp = [f"r{i} = 0" for i in range(12 if vertex else 2)]
    if not vertex:
        temp += [f"t{i} = 0" for i in range(4)]
    lines.append("    float4 " + ", ".join(temp) + ";")

    assembly = re.sub(r"/\*.*?\*/", "", path.read_text(encoding="utf-8-sig"), flags=re.S)
    for line in assembly.splitlines():
        instruction = re.split(r"//|;", line, maxsplit=1)[0].strip().lstrip("+")
        if not instruction or instruction.startswith(("dcl_", "vs.", "ps.")):
            continue
        op, _, operands = instruction.partition(" ")
        if "\t" in op:
            op, operands = instruction.split(None, 1)
        dest, *args = (operand.strip() for operand in operands.split(","))
        if op == "def":
            registers[dest] = f"float4({', '.join(args)})"
            continue
        if op == "tex":
            stage = int(dest[1:])
            lines.append(f"    {dest} = maps[{stage}].Sample(samplers[{stage}], input.uv[{stage}].xy);")
            continue
        if op == "texm3x3pad" and dest in ("t1", "t2"):
            continue
        if op == "texm3x3vspec" and dest == "t3":
            lines.append(f"    t3 = SampleReflection(input, ({source(args[0], registers)}).xyz);")
            continue

        name, _, mask = dest.partition(".")
        target = VERTEX_OUTPUTS.get(name, name)
        expr, width = arithmetic(op, args, registers)
        mask = "x" if name == "oFog" else mask.translate(MASKS) or width or "xyzw"
        if width == "xyzw" and mask != width:
            expr = f"({expr}).{mask}"
        elif width not in ("", "xyzw") and mask != width:
            raise ValueError(f"unexpected destination mask in {instruction}")
        suffix = "" if name == "oFog" or mask == "xyzw" else f".{mask}"
        lines.append(f"    {target}{suffix} = {expr};")
    if vertex:
        lines += ["    output.diffuse = saturate(output.diffuse);",
                  "    output.specular = saturate(output.specular);",
                  "    return output;"]
    else:
        lines += ["    clip(r0.a - alphaTest.x);",
                  "    if (fogColor.w > 0)", "        r0.rgb = lerp(fogColor.rgb, r0.rgb, saturate(input.fog));",
                  "    return r0;"]
    return "\n".join(lines + ["}"])


def main():
    output, *inputs = map(Path, sys.argv[1:])
    shader_text = [PRELUDE]
    entry_names = []
    for path in inputs:
        try:
            shader_text.append(translate(path))
        except ValueError as error:
            raise SystemExit(f"{path}: {error}") from error
        entry_names.append(f'    {{ plShaderID::{path.stem}, "{path.stem}" }},')
    # Keep each literal below the MSVC source string size limit.
    literals = "\n".join('R"wave(\n' + text + '\n)wave"' for text in shader_text)
    output.write_text('constexpr char kWaveShader[] =\n' + literals +
                      ';\n\nconstexpr WaveShaderEntry kWaveShaderEntries[] = {\n' +
                      "\n".join(entry_names) + "\n};\n", encoding="utf-8")


if __name__ == "__main__":
    main()
