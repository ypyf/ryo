"""Exercise target normalization and virtual modules through the real driver."""
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ryo = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(prefix='ryo-compile-if-target-') as temporary:
    root = Path(temporary)
    project = root / 'project'
    project.mkdir()
    source = project / 'main.ryo'
    output = root / 'output.ll'

    def compile_source(text, target=None, executable=ryo, equals=True):
        source.write_text(text)
        arguments = [str(executable), 'compile', str(project), '--emit=llvm-ir',
                     '--opt-level=0', '-o', str(output), '--target-dir', str(root / 'cache')]
        if target:
            arguments += [f'--target={target}'] if equals else ['--target', target]
        return subprocess.run(arguments, capture_output=True, text=True)

    # An intentional frontend error records selection even for architectures
    # whose code generator is outside the current backend's supported set.
    targets = [
        ('x86_64-unknown-linux-gnu', 'linux', 'x86_64', 'gnu', 'unknown', 64, 'little'),
        ('x86_64-pc-windows-msvc19.44', 'windows', 'x86_64', 'msvc', 'pc', 64, 'little'),
        ('x86_64-pc-windows-msvc', 'windows', 'x86_64', 'msvc', 'pc', 64, 'little'),
        ('x86_64-w64-windows-gnu', 'windows', 'x86_64', 'mingw', 'w64', 64, 'little'),
        ('aarch64-apple-macosx15.0', 'macos', 'arm64', 'darwin', 'apple', 64, 'little'),
        ('aarch64-apple-darwin24.0', 'macos', 'arm64', 'darwin', 'apple', 64, 'little'),
        ('aarch64-apple-ios18.0', 'ios', 'arm64', 'darwin', 'apple', 64, 'little'),
        ('aarch64-unknown-linux-android34', 'android', 'arm64', 'android', 'unknown', 64, 'little'),
        ('x86_64-unknown-linux-musl', 'linux', 'x86_64', 'musl', 'unknown', 64, 'little'),
        ('x86_64-unknown-freebsd14.0', 'freebsd', 'x86_64', 'unknown', 'unknown', 64, 'little'),
        ('x86_64-unknown-openbsd7.6', 'openbsd', 'x86_64', 'unknown', 'unknown', 64, 'little'),
        ('x86_64-unknown-netbsd10.0', 'netbsd', 'x86_64', 'unknown', 'unknown', 64, 'little'),
        ('i686-pc-linux-gnu', 'linux', 'x86', 'gnu', 'pc', 32, 'little'),
        ('armv7-unknown-linux-gnueabihf', 'linux', 'arm', 'gnueabihf', 'unknown', 32, 'little'),
        ('armeb-unknown-none-eabi', 'none', 'arm', 'eabi', 'unknown', 32, 'big'),
        ('riscv32-sifive-none-unknown', 'none', 'riscv32', 'unknown', 'sifive', 32, 'little'),
        ('riscv64-sifive-none-unknown', 'none', 'riscv64', 'unknown', 'sifive', 64, 'little'),
        ('wasm32-unknown-wasi', 'wasi', 'wasm32', 'wasi', 'unknown', 32, 'little'),
        ('wasm64-unknown-wasi', 'wasi', 'wasm64', 'wasi', 'unknown', 64, 'little'),
        ('mycpu-custom-myos-myabi', 'myos', 'mycpu', 'myabi', 'custom', 0, 'unknown'),
        ('x86_64-custom-myos-myabi', 'myos', 'x86_64', 'myabi', 'custom', 64, 'little'),
    ]
    for index, (triple, os, arch, abi, vendor, width, byte_order) in enumerate(targets):
        condition = ' && '.join([
            f'sys.target.{key} == "{value}"' for key, value in
            [('os', os), ('arch', arch), ('abi', abi), ('vendor', vendor),
             ('endianness', byte_order)]
        ] + [f'sys.target.pointer_width == {width}'])
        result = compile_source(
            'import "std/sys";\n'
            f'compile_if {condition} {{\n'
            '    func main() { target_matched(); }\n'
            '} else { func main() { target_mismatch(); } }\n',
            triple, equals=index % 2 == 0)
        assert result.returncode != 0, (triple, result)
        assert 'target_matched' in result.stderr and 'target_mismatch' not in result.stderr, (
            triple, result.stderr)

    for triple in ('x86_64-unknown-linux-gnu', 'x86_64-pc-windows-msvc',
                   'aarch64-apple-macosx15.0'):
        result = compile_source(
            'import { target } from "std/sys";\n'
            'compile_if target.pointer_width == 64 { func main() {} }\n'
            'else { import "unavailable"; }\n', triple)
        assert result.returncode == 0, (triple, result.stderr)
        ir = output.read_text()
        assert f'target triple = "{triple}"' in ir, (triple, ir)
        assert '@ryo.global' not in ir, ir

    # The virtual module remains usable without a standard-library installation.
    isolated = root / 'bin' / ryo.name
    isolated.parent.mkdir()
    shutil.copy2(ryo, isolated)
    result = compile_source('func main() {}\n', executable=isolated)
    assert result.returncode == 0, result.stderr
    baseline = set(re.findall(r'^declare .*', output.read_text(), re.MULTILINE))
    result = compile_source(
        'import "std/sys" as environment;\n'
        'compile_if environment.target.pointer_width == 64 { func main() {} }\n'
        'else { import "unavailable"; }\n', executable=isolated)
    assert result.returncode == 0, result.stderr
    ir = output.read_text()
    assert '@ryo.global' not in ir, ir
    assert set(re.findall(r'^declare .*', ir, re.MULTILINE)) == baseline, ir
