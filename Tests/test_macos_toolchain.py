"""Smoke-test the release archive outside the build tree without clang on PATH."""
import os
from pathlib import Path
import platform
import subprocess
import sys
import tempfile

archive = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(prefix='ryo release ') as temporary:
    root = Path(temporary)
    subprocess.run(['tar', '-xzf', archive, '-C', root], check=True)
    ryo = root / archive.name.removesuffix('.tar.gz') / 'bin' / 'ryo'
    project = root / 'project'
    project.mkdir()
    (project / 'main.ryo').write_text(
        'import "std/fmt";\nfunc main() { fmt.print("{}", 42); }\n'
    )
    tools = root / 'empty'
    tools.mkdir()
    for cpu, arch in (('aarch64', 'arm64'), ('x86_64', 'x86_64')):
        output = root / arch
        subprocess.run([ryo, 'build', project, f'--target={cpu}-apple-macosx15.0', '-o', output],
                       cwd=root, env=dict(os.environ, PATH=str(tools)), check=True)
        actual = subprocess.check_output(['/usr/bin/xcrun', 'lipo', '-archs', output], text=True)
        assert actual.split() == [arch], f'{output} expected {arch}, got {actual}'
    result = subprocess.check_output([root / platform.machine()], cwd=root, text=True)
    assert result == '42', repr(result)
