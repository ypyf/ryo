"""Contract tests for the Python runner; compiler responses are synthetic."""
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from run_case import diagnostic_headers, discover, read_directives, run_case


class RunnerTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name).resolve()
        self.project = self.root / 'project'
        self.project.mkdir()
        self.source = self.project / 'main.ryo'

    def run_fixture(self, directives, status=0, stderr='', artifact=True):
        self.source.write_text('func main() {}\n' + directives)

        def response(argv, **kwargs):
            if artifact and '-o' in argv:
                Path(argv[argv.index('-o') + 1]).write_text('artifact')
            return subprocess.CompletedProcess(argv, status, '', stderr)

        with patch('run_case.subprocess.run', side_effect=response):
            run_case(self.source, self.root / 'compiler')

    def test_primary_diagnostics_exclude_notes_and_source_excerpts(self):
        text = ('/tmp/project: backend error\n'
                '/tmp/main.ryo:1:2: no common type: bool, string\n'
                '1 | var x = Box{value: 1};\n'
                '  | ^^^^^\n'
                '/tmp/other.ryo:3:4: note: another origin\n')
        self.assertEqual(diagnostic_headers(text), text.splitlines()[:2])

    def test_windows_diagnostic_paths(self):
        self.assertEqual(diagnostic_headers('C:\\work\\a.ryo:1:2: bad type\n'),
                         ['C:\\work\\a.ryo:1:2: bad type'])

    def test_compile_success_requires_artifact(self):
        with self.assertRaisesRegex(AssertionError, 'missing output artifact'):
            self.run_fixture('// RUN: compile\n', artifact=False)

    def test_negative_case_requires_expected_diagnostic(self):
        with self.assertRaises(AssertionError):
            self.run_fixture('// RUN: compile\n// EXIT: 1\n'
                             '// STDERR-CONTAINS: "expected diagnostic"\n',
                             status=1, stderr='different diagnostic')

    def test_crash_does_not_satisfy_compile_failure(self):
        with self.assertRaises(AssertionError):
            self.run_fixture('// RUN: compile\n// EXIT: 1\n', status=-11)

    def test_runtime_failure_is_separate_from_compilation(self):
        self.run_fixture('// RUN: execute\n// EXIT: failure\n', status=-6)
        with self.assertRaises(AssertionError):
            self.run_fixture('// RUN: compile\n// EXIT: failure\n', status=-6)

    def test_timeout_is_not_an_expected_failure(self):
        self.source.write_text('// RUN: compile\n// EXIT: 1\n')
        with patch('run_case.subprocess.run', side_effect=subprocess.TimeoutExpired('compiler', 1)):
            with self.assertRaises(subprocess.TimeoutExpired):
                run_case(self.source, self.root / 'compiler')

    def test_directives_preserve_steps_escaping_and_source_relative_paths(self):
        self.source.write_text('''func main() {}
// PROJECT: .
// RUN: compile --emit=llvm-ir '--target=some target'
// ARTIFACT-CONTAINS: "first"
// ARTIFACT-CONTAINS: "second"
// RUN: build
// CWD: nested
// DIRECTORY: server
// RUN: execute
// STDOUT-EXACT: "a\\nb\\n"
// STDERR-REGEX: "x\\\\d+"
// STDOUT-FILE: "../expected.txt"
''')
        project, steps = read_directives(self.source)
        self.assertEqual(project, self.project)
        self.assertEqual(steps[0]['args'], ['--emit=llvm-ir', '--target=some target'])
        self.assertEqual(steps[0]['artifact']['contains'], ['first', 'second'])
        self.assertEqual(steps[1]['cwd'], 'nested')
        self.assertEqual(steps[1]['directory'], 'server')
        self.assertEqual(steps[2]['stdout']['exact'], 'a\nb\n')
        self.assertEqual(steps[2]['stderr']['regex'], [r'x\d+'])
        self.assertEqual(steps[2]['stdout']['file'], str(self.root / 'expected.txt'))

    def test_expectation_requires_a_process(self):
        self.source.write_text('// EXIT: 1\n')
        with self.assertRaisesRegex(ValueError, 'requires a preceding RUN'):
            read_directives(self.source)

    def test_direct_suite_runs_both_optimization_levels_in_isolation(self):
        self.source.write_text('test {}\n')
        (self.project / 'neighbor.ryo').write_text('test {}\n')
        working_directories = []
        arguments = []

        def response(argv, **kwargs):
            working_directories.append(kwargs['cwd'])
            arguments.append(argv)
            self.assertEqual(kwargs['cwd'], self.project)
            self.assertTrue((kwargs['cwd'] / 'main.ryo').is_file())
            self.assertTrue((kwargs['cwd'] / 'neighbor.ryo').exists())
            Path(argv[argv.index('-o') + 1]).write_text('artifact')
            return subprocess.CompletedProcess(argv, 0, '', '')

        with patch('run_case.subprocess.run', side_effect=response):
            run_case(self.source, self.root / 'compiler')
        self.assertEqual([a[-1] for a in arguments], ['--opt-level=0', '--opt-level=3'])
        self.assertTrue(all(a[1] == 'test' for a in arguments))
        self.assertTrue(all(p.exists() for p in working_directories))

    def test_explicit_project_preserves_support_files(self):
        self.source.write_text('test {}\n// PROJECT: .\n')
        (self.project / 'helpers.ryo').write_text('func helper() {}\n')
        (self.project / 'model').mkdir()
        (self.project / 'model/types.ryo').write_text('type Item struct {}\n')

        def response(argv, **kwargs):
            self.assertTrue((kwargs['cwd'] / 'helpers.ryo').exists())
            self.assertTrue((kwargs['cwd'] / 'model/types.ryo').exists())
            Path(argv[argv.index('-o') + 1]).write_text('artifact')
            return subprocess.CompletedProcess(argv, 0, '', '')

        with patch('run_case.subprocess.run', side_effect=response):
            run_case(self.source, self.root / 'compiler')

    def test_discovery_separates_suites_from_annotated_external_sources(self):
        (self.root / 'cases/syntax').mkdir(parents=True)
        (self.root / 'cases/syntax/forms.ryo').write_text('test {}\n')
        case = self.root / 'cases/diagnostics/missing'
        case.mkdir(parents=True)
        (case / 'main.ryo').write_text('// RUN: compile\n// EXIT: 1\n')
        (case / 'support.ryo').write_text('func support() {}\n')
        self.assertEqual([name for name, _ in discover(self.root / 'cases')],
                         ['diagnostics/missing', 'syntax/forms'])

if __name__ == '__main__':
    unittest.main()
