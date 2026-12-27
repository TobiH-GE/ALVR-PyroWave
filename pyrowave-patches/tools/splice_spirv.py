"""Replace one compute shader's SPIR-V inside PyroWave's slangmosh.hpp (2026-12-25).

slangmosh (Granite's shader packer) is not buildable from PyroWave's minimal Granite checkout, so
the shader is compiled with the Vulkan SDK's glslc (-O, SPIR-V 1.3 like the rest of the bank),
stripped, and put into spirv_bank in place of the old words; every later program's offset moves by
the difference. The reflection data stays: bindings, push constant size and spec constants must
not change (resolve_rate_control.comp keeps them).

Usage: python splice_spirv.py <slangmosh.hpp in> <out> <shader.comp> <program name>
"""
import re
import struct
import subprocess
import sys
import tempfile
import os

SDK = r'C:\VulkanSDK\1.4.350.0\Bin'


def main():
    src, dst, comp, name = sys.argv[1:5]
    tmp = tempfile.mkdtemp()
    spv = os.path.join(tmp, 'a.spv')
    spvs = os.path.join(tmp, 'b.spv')
    subprocess.check_call([os.path.join(SDK, 'glslc'), '-O', '--target-env=vulkan1.1', '-fshader-stage=comp', comp, '-o', spv])
    subprocess.check_call([os.path.join(SDK, 'spirv-opt'), '--strip-debug', spv, '-o', spvs])
    subprocess.check_call([os.path.join(SDK, 'spirv-val'), '--target-env', 'vulkan1.1', spvs])
    blob = open(spvs, 'rb').read()
    new_words = list(struct.unpack('<%dI' % (len(blob) // 4), blob))

    text = open(src, 'rb').read().decode('utf-8')
    m = re.search(r'this->%s\s*=\s*device\.request_program\(spirv_bank \+ (\d+), (\d+), &layout\);' % re.escape(name), text)
    if not m:
        sys.exit('program %s not found' % name)
    off, size = int(m.group(1)), int(m.group(2))
    old_count = size // 4
    start = text.index('static const uint32_t spirv_bank[] =')
    open_b = text.index('{', start)
    close_b = text.index('};', open_b)
    words = [int(w[:-1], 16) for w in re.findall(r'0x[0-9a-fA-F]+u', text[open_b:close_b])]
    words[off:off + old_count] = new_words
    delta = len(new_words) - old_count
    nl = '\r\n' if '\r\n' in text else '\n'
    lines = []
    for i in range(0, len(words), 8):
        lines.append('\t' + ', '.join('0x%08xu' % w for w in words[i:i + 8]) + ',')
    body = nl + nl.join(lines) + nl
    text = text[:open_b + 1] + body + text[close_b:]

    def fix(mm):
        o, s = int(mm.group(1)), int(mm.group(2))
        if o == off:
            s = len(new_words) * 4
        elif o > off:
            o += delta
        return 'spirv_bank + %d, %d' % (o, s)
    text = re.sub(r'spirv_bank \+ (\d+), (\d+)', fix, text)
    open(dst, 'wb').write(text.encode('utf-8'))
    print('%s: %d -> %d words, later offsets moved by %d' % (name, old_count, len(new_words), delta))


if __name__ == '__main__':
    main()
