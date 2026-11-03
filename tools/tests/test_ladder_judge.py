"""Regression tests for the landing gate; run with unittest discover."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

JUDGE = Path(__file__).resolve().parents[1] / 'ladder-judge.py'


def function(name, reason='unsupported', count=1, qualifier=''):
    return (f'(Function {name}{qualifier}\n'
            + ''.join(f'  (Placeholder "{reason}" @src/shared.h:4:2)\n'
                      for _ in range(count)) + ')\n')


class LadderJudgeTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        for side in ['base', 'new']:
            (self.root / side).mkdir()

    def write(self, side, dump, tus=None):
        directory = self.root / side
        (directory / 'ir.out').write_text(dump)
        if tus is not None:
            (directory / 'tu-list.txt').write_text('\n'.join(tus) + '\n')

    def judge(self, expected, *args):
        result = subprocess.run(
            [sys.executable, str(JUDGE), str(self.root / 'base/ir.out'),
             str(self.root / 'new/ir.out'), *map(str, args)],
            text=True, capture_output=True)
        self.assertEqual(result.returncode, expected, result.stdout + result.stderr)
        return result.stdout + result.stderr

    def test_inserted_tu_and_line_shift_do_not_gain(self):
        self.write('base', function('$tu1::Checker::check'), ['src/check.cpp'])
        self.write('new', function('$tu2::Checker::check').replace(':4:2', ':9:2'),
                   ['src/added.cpp', 'src/check.cpp'])
        self.judge(0)

    def test_same_leaf_in_different_tu_is_still_a_gain(self):
        self.write('base', function('$tu1::check'), ['src/a/check.cpp', 'src/b/check.cpp'])
        self.write('new', function('$tu2::check'), ['src/a/check.cpp', 'src/b/check.cpp'])
        self.judge(1)

    def test_same_tu_gains_occurrence_after_renumber(self):
        self.write('base', function('$tu1::check'), ['src/check.cpp'])
        self.write('new', function('$tu2::check', count=2), ['src/a.cpp', 'src/check.cpp'])
        self.judge(1)

    def test_template_arguments_and_reason_names_are_normalized(self):
        self.write('base', function('box<$tu1::C>::f', 'cannot copy $tu1::C::value'),
                   ['src/c.cpp'])
        self.write('new', function('box<$tu2::C>::f', 'cannot copy $tu2::C::value'),
                   ['src/a.cpp', 'src/c.cpp'])
        self.judge(0)

    def test_bodyless_functions_follow_tu_identity(self):
        self.write('base', function('$tu1::f', count=0, qualifier=' no-body-called'),
                   ['src/c.cpp'])
        self.write('new', function('$tu2::f', count=0, qualifier=' no-body-called'),
                   ['src/a.cpp', 'src/c.cpp'])
        self.judge(0)
        self.write('new', function('$tu1::f', count=0, qualifier=' no-body-called'),
                   ['src/a.cpp', 'src/c.cpp'])
        self.judge(1)

    def test_dead_bucket_keeps_parameter_and_deleted_copy_evidence(self):
        dump = '''(Function $tu1::C::C deleted
  (Param this (Pointer (Struct $tu1::C)))
  (Param other (Reference (Struct $tu1::C))))
(Function Box<$tu1::C>::push
  (Param this (Pointer (Struct Box<$tu1::C>)))
  (Param value (Reference (Struct $tu1::C)))
  (Placeholder "$tu1::C: no callable copy constructor" @src/shared.h:4:2))
'''
        self.write('base', dump, ['src/c.cpp'])
        self.write('new', dump.replace('$tu1', '$tu2'), ['src/a.cpp', 'src/c.cpp'])
        output = self.judge(0)
        self.assertIn('concrete Placeholders: base=0 new=0', output)
        self.assertIn('[temp.inst]/3-dead (excluded from the verdict): base=1 new=1', output)

    def test_legacy_dumps_keep_ordinal_comparison(self):
        self.write('base', function('$tu1::f'))
        self.write('new', function('$tu1::f'))
        self.judge(0)
        self.write('new', function('$tu2::f'))
        self.judge(1)

    def test_one_sided_or_incomplete_manifest_is_error(self):
        self.write('base', function('$tu1::f'), ['src/c.cpp'])
        self.write('new', function('$tu2::f'))
        self.judge(2)
        self.write('new', function('$tu2::f'), ['src/c.cpp'])
        self.judge(2)

    def test_duplicate_or_empty_manifest_is_error(self):
        self.write('base', function('$tu1::f'), ['src/c.cpp'])
        for tus in [[], ['src/c.cpp', './src/c.cpp']]:
            self.write('new', function('$tu1::f'), tus)
            self.judge(2)

    def test_explicit_manifests(self):
        self.write('base', function('$tu1::f'))
        self.write('new', function('$tu2::f'))
        old = self.root / 'old.txt'
        new = self.root / 'new.txt'
        old.write_text('src/c.cpp\n')
        new.write_text('src/a.cpp\nsrc/c.cpp\n')
        self.judge(0, '--base-tus', old, '--new-tus', new)


if __name__ == '__main__':
    unittest.main()
