"""Regression tests for the landing gate; run with unittest discover."""
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

JUDGE = Path(__file__).resolve().parents[1] / 'ladder-judge.py'
CENSUS = JUDGE.with_name('placeholder-census.sh')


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

    def test_dropped_body_is_a_gain_whatever_the_base_carries(self):
        whole = '(Function F::g\n)\n(Function main\n)\n'
        dropped = '(Function F::g no-body-called)\n(Function main\n)\n'
        extern = '(Function F::g no-body-extern)\n(Function main\n)\n'
        for new in (dropped, extern):
            self.write('base', whole)
            self.write('new', new)
            self.assertIn('+1  F::g', self.judge(1))
            self.write('base', new)
            self.judge(0)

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

    def qualified_copy_dump(self, qualified=True, deleted=True, live=False,
                            evidence_owner=None, wrong_member=False):
        cls = 'ns::C<other::T>'
        evidence = evidence_owner or cls
        owner = 'ns::Box<' + cls + '>'
        member = evidence if qualified else 'C'
        if wrong_member:
            member = 'other::C<other::T>'
        def copy(c, m, qualifier):
            return (f'  (Function {c}::{m}{qualifier}\n'
                    f'    (Param this (Pointer (Struct {c})))\n'
                    f'    (Param other (Reference (Struct {c}))))\n')
        dump = copy(evidence, member, ' deleted' if deleted else '')
        if live:
            dump += copy(evidence, member, '')
        # Copying Box requires copying C, but no parameter names C directly:
        # this exercises the own-copy-member leg as well as the deleted index.
        dump += (f'  (Function {owner}::{owner if qualified else "Box"}\n'
                 f'    (Param this (Pointer (Struct {owner})))\n'
                 f'    (Param other (Reference (Struct {owner})))\n'
                 f'    (Placeholder "{cls}: no callable copy constructor" @x:1:1))\n')
        return '(Module\n' + dump + ')\n'

    def assert_dead_counts(self, dump, concrete, dead):
        self.write('base', dump)
        self.write('new', dump)
        output = self.judge(0)
        self.assertIn(f'concrete Placeholders: base={concrete} new={concrete}', output)
        self.assertIn(f'base={dead} new={dead}', output)
        census = subprocess.run([str(CENSUS), str(self.root / 'new/ir.out'), '--counts'],
                                capture_output=True, text=True)
        self.assertEqual(census.returncode, 0, census.stdout + census.stderr)
        self.assertIn(f'concrete={concrete} dependent=0 dead={dead}', census.stdout)

    def test_qualified_constructor_owner_in_both_censuses(self):
        self.assert_dead_counts(self.qualified_copy_dump(), 0, 1)
        self.write('base', self.qualified_copy_dump(qualified=False))
        self.write('new', self.qualified_copy_dump())
        self.judge(0)

    def test_qualified_copy_needs_deleted_evidence(self):
        self.assert_dead_counts(self.qualified_copy_dump(deleted=False), 1, 0)

    def test_qualified_live_copy_still_vetoes_dead_bucket(self):
        self.assert_dead_counts(self.qualified_copy_dump(live=True), 1, 0)

    def test_qualified_homonym_does_not_prove_deletion(self):
        self.assert_dead_counts(self.qualified_copy_dump(evidence_owner='other::C<other::T>'), 1, 0)

    def test_partial_constructor_name_match_is_not_an_owner(self):
        self.assert_dead_counts(self.qualified_copy_dump(wrong_member=True), 1, 0)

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

    def bodyless_map(self, names):
        path = self.root / 'names.json'
        path.write_text(json.dumps(names))
        return ['--base-bodyless-name-map', path]

    def bodyless(self, name):
        return function(name, count=0, qualifier=' no-body-called')

    def test_explicit_bodyless_rename_preserves_counts(self):
        self.write('base', self.bodyless('old::f'))
        self.write('new', self.bodyless('new::f'))
        self.judge(1)  # No implicit qualification matching.
        args = self.bodyless_map({'old::f': 'new::f'})
        output = self.judge(0, *args)
        self.assertIn('bodyless identity map (1 occurrence(s)): old::f -> new::f', output)
        self.write('new', self.bodyless('new::f') * 2)
        self.judge(1, *args)
        self.write('new', self.bodyless('new::f') + self.bodyless('unrelated'))
        self.judge(1, *args)

    def test_bodyless_map_rejects_absent_names_and_collisions(self):
        self.write('base', self.bodyless('old::f') + self.bodyless('other'))
        self.write('new', self.bodyless('new::f') + self.bodyless('other'))
        for names in ({'absent': 'new::f'}, {'old::f': 'absent'},
                      {'old::f': 'other'}, {'old::f': 'new::f', 'other': 'new::f'}):
            with self.subTest(names=names):
                self.judge(2, *self.bodyless_map(names))

    def test_bodyless_map_rejects_duplicate_keys_and_invalid_json_shapes(self):
        self.write('base', self.bodyless('old::f'))
        self.write('new', self.bodyless('new::f'))
        for names in ({}, [], {'old::f': None}, {'old::f': ''}):
            with self.subTest(names=names):
                self.judge(2, *self.bodyless_map(names))
        path = self.root / 'duplicate.json'
        path.write_text('{"old::f":"new::f", "old::f":"new::f"}')
        self.judge(2, '--base-bodyless-name-map', path)

    def test_bodyless_map_cannot_hide_debt_in_closures(self):
        for old, new in [('old::f', '__lambda_1::f'), ('__lambda_1::f', 'new::f'),
                         ('__lambda_1::f', '__lambda_2::f')]:
            with self.subTest(old=old, new=new):
                self.write('base', self.bodyless(old))
                self.write('new', self.bodyless(new))
                self.judge(2, *self.bodyless_map({old: new}))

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
