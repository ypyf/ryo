"""Check the real driver's target forwarding without requiring cross SDKs."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ryo = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(prefix='ryo-driver-target-') as temporary:
    root = Path(temporary)
    (root / 'main.ryo').write_text('func main() {}\n')
    (root / 'native.c').write_text('int native(void) { return 0; }\n')
    (root / 'native').mkdir()
    library_file = root / 'native' / 'libhelper.a'
    library_file.touch()
    runtime_library = root / 'libryo_runtime.a'
    runtime_library.touch()
    (root / 'ryo.toml').write_text(
        'name = "driver-target"\n\n[native.fixture]\n'
        'library_files = ["native/libhelper.a"]\n'
        'c_args = ["-DUSE_FEATURE=1"]\n'
        'link_args = ["-Wl,-rpath,@loader_path"]\n')
    invocation = root / 'invocation'
    invocation.mkdir()
    (invocation / 'ryo.toml').write_text('name = ""\n')
    log = root / 'clang.jsonl'
    clang = root / 'clang'
    clang.write_text('#!' + sys.executable + '\n'
                     'import json, os, pathlib, sys\n'
                     'with open(os.environ["RYO_CLANG_LOG"], "a") as f:\n'
                     '    f.write(json.dumps(sys.argv[1:]) + "\\n")\n'
                     'pathlib.Path(sys.argv[sys.argv.index("-o") + 1]).touch()\n')
    clang.chmod(0o755)
    env = dict(os.environ, PATH=str(root) + os.pathsep + os.environ['PATH'],
               RYO_CLANG_LOG=str(log))
    for target in ('aarch64-unknown-linux-gnu', 'x86_64-pc-windows-msvc'):
        log.write_text('')
        arguments = [f'--target={target}', '--opt-level=0',
                     f'--runtime-library={runtime_library}']
        sdk = root / 'target SDK'
        subprocess.run([str(ryo), 'build', str(root), *arguments, f'--sysroot={sdk}',
                        f'--c-source={root / "native.c"}', '-o', str(root / 'output')],
                       cwd=invocation, env=env, check=True, capture_output=True, text=True)
        calls = [json.loads(line) for line in log.read_text().splitlines()]
        assert len(calls) == 2, calls
        for call in calls:
            assert [v for v in call if v.startswith('--target=')] == [f'--target={target}'], call
            assert [v for v in call if v.startswith('--sysroot=')] == [f'--sysroot={sdk}'], call
        assert '-x' in calls[0] and 'c' in calls[0], calls
        assert '-DUSE_FEATURE=1' in calls[0], calls
        assert '-DUSE_FEATURE=1' not in calls[1], calls
        assert '-c' not in calls[1], calls
        assert str(library_file.resolve()) in calls[1], calls
        assert str(runtime_library) in calls[1], calls
        assert '-Wl,-rpath,@loader_path' in calls[1], calls
        assert '-Wl,-rpath,@loader_path' not in calls[0], calls
        ir = root / 'output.ll'
        subprocess.run([str(ryo), 'compile', '..', *arguments, '--emit=llvm-ir', '-o', str(ir)],
                       cwd=invocation, env=env, check=True, capture_output=True, text=True)
        assert f'target triple = "{target}"' in ir.read_text()

    if sys.platform == 'darwin':
        project = root / 'project'
        project.mkdir()
        (project / 'main.ryo').write_text('func main() {}\n')
        clang.write_text('#!/bin/sh\nexit 99\n')
        for args, message in (
            (['--target=x86_64-apple-macosx14.0'], 'requires macOS 15'),
            (['--target=aarch64-unknown-linux-gnu'], '--runtime-library'),
            (['--runtime-library', str(root / 'missing.a')], 'runtime library does not exist'),
            (['--runtime-library'], '--runtime-library requires a path'),
            (['--runtime-library='], '--runtime-library requires a path'),
            ([f'--c-source={root / "native.c"}'], 'C source compilation failed'),
        ):
            result = subprocess.run([ryo, 'build', project, *args], cwd=invocation,
                                    env=env, capture_output=True, text=True)
            assert result.returncode != 0 and message in result.stderr, (args, result.stderr)
