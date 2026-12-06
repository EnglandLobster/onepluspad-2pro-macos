#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Tests for tools/pr-check --plan, template design-issue line and oversized-change gate."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
PR_CHECK = REPO / 'tools/pr-check'

COMPLETE_PLAN = """## 1. What is the gap, and is it worth closing?
Users lose native extended BLE advertising because bluetoothd disables BT-spec sets.

## 2. Where does the gap begin?
Stock bluetoothd caches LEHardwareModel before 0xfc79 and the shim reports BCM4355.

## 3. What is the least mechanism needed?
Update boot-args and chip ID in ErhaiBtHciShim.h instead of emulating VSCs.

## 4. How do we know it works?
Host unit test for the shim plus live bluetoothd log confirming native 0x2035..0x203d.
"""

CHINESE_PLAN = """### 差异是什么、值不值得
用户态控制更新在并发调用下可能出现状态乱序。

### 差异从哪里开始
IOUserClient 默认读锁允许并发进入控制更新路径。

### 最少要多少
只串行化控制状态与传输更新，不在锁内发 Mach 消息。

### 怎么知道成了
主机单元测试覆盖状态快照与端口交换顺序。
"""

MISSING_Q3_PLAN = """## 1. Gap
Users lose hardware feature X.

## 2. Origin
The register is never programmed in driver Y.

## 4. Verification
Host test verifies the register sequence.
"""

EMPTY_Q2_PLAN = """## 1. Gap
Users lose hardware feature X.

## 2. Origin
<!-- fill later -->

## 3. Least mechanism
Write the missing register once in init.

## 4. Verification
Host test checks the register write.
"""


def run_git(repo, *args):
    subprocess.run(['git', '-C', repo, *args], check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)


def init_sample_repo(tmp):
    repo = Path(tmp)
    run_git(repo, 'init', '-q', '-b', 'main')
    run_git(repo, 'config', 'user.name', 'Test User')
    run_git(repo, 'config', 'user.email', 'test@example.invalid')
    (repo / '.github').mkdir()
    (repo / 'docs').mkdir()
    shutil.copy2(REPO / 'CONTRIBUTING.en.md', repo / 'CONTRIBUTING.en.md')
    shutil.copy2(REPO / 'docs/contributing-examples.en.md', repo / 'docs/contributing-examples.en.md')
    shutil.copy2(REPO / '.github/pull_request_template.md', repo / '.github/pull_request_template.md')
    shutil.copy2(REPO / '.github/review-prompt.md', repo / '.github/review-prompt.md')
    (repo / 'pins').mkdir()
    (repo / 'pins/empty.toml').write_text('# SPDX-License-Identifier: BSD-2-Clause-Patent\n', encoding='utf-8')
    run_git(repo, 'add', '.')
    run_git(repo, 'commit', '-q', '-m', 'base: initial fixture')
    return repo


def make_pr_body(design_line):
    prefix = f'{design_line}\n\n' if design_line is not None else ''
    return (prefix +
            '## 现象与根因 / Symptom and root cause\n\nObserved gap and root cause.\n\n'
            '## 改动 / Change\n\nMinimal change at the origin layer.\n\n'
            '## 自审 / Self-review\n\nACCEPT in a fresh session.\n\n'
            '## 验证 / Validation\n\nUnit tests pass.\n\n'
            '## AI 协助 / AI assistance\n\nnone\n\n'
            '## 来源与许可 / Sources and licensing\n\nnone\n')


class PrCheckTests(unittest.TestCase):
    def run_check(self, cwd, *args):
        return subprocess.run([sys.executable, str(PR_CHECK), *args], cwd=cwd,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

    def test_plan_passes_when_four_questions_answered(self):
        with tempfile.TemporaryDirectory() as tmp:
            for name, text in (('en.md', COMPLETE_PLAN), ('zh.md', CHINESE_PLAN)):
                plan = Path(tmp) / name
                plan.write_text(text, encoding='utf-8')
                res = self.run_check(REPO, '--plan', str(plan))
                self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                self.assertIn('## Before writing code', res.stdout)
                self.assertIn('## Examples', res.stdout)
                self.assertIn('PROCEED, REVISE or OPEN DESIGN ISSUE', res.stdout)
                self.assertIn('## Plan', res.stdout)

    def test_plan_fails_when_question_missing_or_empty(self):
        with tempfile.TemporaryDirectory() as tmp:
            missing = Path(tmp) / 'missing.md'
            missing.write_text(MISSING_Q3_PLAN, encoding='utf-8')
            res = self.run_check(REPO, '--plan', str(missing))
            self.assertEqual(res.returncode, 1)
            self.assertIn('FAIL plan Q3 (least mechanism)', res.stdout)

            empty = Path(tmp) / 'empty.md'
            empty.write_text(EMPTY_Q2_PLAN, encoding='utf-8')
            res = self.run_check(REPO, '--plan', str(empty))
            self.assertEqual(res.returncode, 1)
            self.assertIn('FAIL plan Q2 (origin & layer)', res.stdout)

    def test_template_design_line_and_oversized_gate(self):
        with tempfile.TemporaryDirectory() as tmp:
            repo = init_sample_repo(tmp)
            run_git(repo, 'checkout', '-q', '-b', 'feat')
            # Touch 3 modules so the change exceeds the 2-module threshold.
            for mod in ('mod/a', 'mod/b', 'mod/c'):
                d = repo / mod
                d.mkdir(parents=True)
                (d / 'item.txt').write_text('# SPDX-License-Identifier: BSD-2-Clause-Patent\nok\n', encoding='utf-8')
            run_git(repo, 'add', '.')
            run_git(repo, 'commit', '-q', '-m', 'mod: add fixture files across three modules',
                    '-m', 'Exercise the oversized-change design-issue gate.')

            body = Path(tmp) / 'body.md'
            body.write_text(make_pr_body(None), encoding='utf-8')
            res = self.run_check(repo, '--base', 'main', '--pr-body', str(body), '--no-tests')
            self.assertEqual(res.returncode, 1)
            self.assertIn('FAIL template 设计 issue / Design issue', res.stdout)
            self.assertIn('FAIL size ', res.stdout)

            body.write_text(make_pr_body('设计 issue / Design issue: <!-- empty -->'), encoding='utf-8')
            res = self.run_check(repo, '--base', 'main', '--pr-body', str(body), '--no-tests')
            self.assertEqual(res.returncode, 1)
            self.assertIn('FAIL template 设计 issue / Design issue', res.stdout)
            self.assertIn('FAIL size ', res.stdout)

            body.write_text(make_pr_body('设计 issue / Design issue: N/A'), encoding='utf-8')
            res = self.run_check(repo, '--base', 'main', '--pr-body', str(body), '--no-tests')
            self.assertEqual(res.returncode, 1)
            self.assertIn('FAIL size ', res.stdout)

            body.write_text(make_pr_body('设计 issue / Design issue: #42'), encoding='utf-8')
            res = self.run_check(repo, '--base', 'main', '--pr-body', str(body), '--no-tests')
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertIn('CHECK size ', res.stdout)

            body.write_text(make_pr_body('设计 issue / Design issue: agreed in architecture review'), encoding='utf-8')
            res = self.run_check(repo, '--base', 'main', '--pr-body', str(body), '--no-tests')
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

            rev = self.run_check(repo, '--review', '--base', 'main', '--pr-body', str(body))
            self.assertEqual(rev.returncode, 0, rev.stdout + rev.stderr)
            self.assertIn('## Purpose and method', rev.stdout)
            self.assertIn('## Design rules', rev.stdout)
            self.assertIn('### Hard rules', rev.stdout)
            self.assertIn('## Examples', rev.stdout)
            self.assertIn('Fill in every table below', rev.stdout)

    def test_kernel_patch_series_bijection(self):
        with tempfile.TemporaryDirectory() as tmp:
            repo = init_sample_repo(tmp)
            pdir = repo / 'kernel/patches/xnu-test'
            for rel in ('droidvm/0001-import.patch', 'local/first-change.patch', 'platform/armdt-options.patch'):
                p = pdir / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text('SPDX-License-Identifier: APSL-2.0\n', encoding='utf-8')
            (pdir / 'series').write_text(
                '# SPDX-License-Identifier: APSL-2.0\ndroidvm/0001-import.patch\nlocal/first-change.patch\n',
                encoding='utf-8',
            )
            run_git(repo, 'add', '.')
            run_git(repo, 'commit', '-q', '-m', 'kernel: add matching patch series')
            run_git(repo, 'checkout', '-q', '-b', 'feat')

            # Normal matching series (with platform/ outside series) passes.
            (pdir / 'local/second-change.patch').write_text('SPDX-License-Identifier: APSL-2.0\n', encoding='utf-8')
            (pdir / 'series').write_text(
                '# SPDX-License-Identifier: APSL-2.0\ndroidvm/0001-import.patch\n'
                'local/first-change.patch\nlocal/second-change.patch\n',
                encoding='utf-8',
            )
            run_git(repo, 'add', '.')
            run_git(repo, 'commit', '-q', '-m', 'kernel: add second local patch')
            res = self.run_check(repo, '--base', 'main', '--no-tests')
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

            # Extra patch file not in series fails.
            (pdir / 'local/extra.patch').write_text('SPDX-License-Identifier: APSL-2.0\n', encoding='utf-8')
            run_git(repo, 'add', '.')
            run_git(repo, 'commit', '-q', '--amend', '--no-edit')
            res = self.run_check(repo, '--base', 'main', '--no-tests')
            self.assertEqual(res.returncode, 1)
            self.assertIn('FAIL series kernel/patches/xnu-test/local/extra.patch', res.stdout)
            (pdir / 'local/extra.patch').unlink()
            run_git(repo, 'add', '-A')

            # Missing patch file listed in series fails.
            (pdir / 'series').write_text(
                '# SPDX-License-Identifier: APSL-2.0\ndroidvm/0001-import.patch\n'
                'local/first-change.patch\nlocal/second-change.patch\nlocal/missing.patch\n',
                encoding='utf-8',
            )
            run_git(repo, 'add', '.')
            run_git(repo, 'commit', '-q', '--amend', '--no-edit')
            res = self.run_check(repo, '--base', 'main', '--no-tests')
            self.assertEqual(res.returncode, 1)
            self.assertIn('FAIL series kernel/patches/xnu-test/series: lists missing patch "local/missing.patch"',
                          res.stdout)

            # Duplicate line in series fails.
            (pdir / 'series').write_text(
                '# SPDX-License-Identifier: APSL-2.0\ndroidvm/0001-import.patch\n'
                'local/first-change.patch\nlocal/second-change.patch\nlocal/first-change.patch\n',
                encoding='utf-8',
            )
            run_git(repo, 'add', '.')
            run_git(repo, 'commit', '-q', '--amend', '--no-edit')
            res = self.run_check(repo, '--base', 'main', '--no-tests')
            self.assertEqual(res.returncode, 1)
            self.assertIn('FAIL series kernel/patches/xnu-test/series: duplicate entry "local/first-change.patch"',
                          res.stdout)


if __name__ == '__main__':
    unittest.main()
