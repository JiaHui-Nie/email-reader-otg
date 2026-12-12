"""Exercise release notes against real temporary Git histories."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


SCRIPT = Path(__file__).with_name('generate_changelog.py')


class ChangelogTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix='email-changelog-')
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.environment = os.environ.copy()
        for key in tuple(self.environment):
            if key.startswith('GIT_'):
                del self.environment[key]
        self.environment.update({
            'GIT_CONFIG_NOSYSTEM': '1', 'GIT_CONFIG_GLOBAL': os.devnull,
            'GIT_TERMINAL_PROMPT': '0',
        })
        self.git('init', '-b', 'main')
        self.git('config', 'user.name', 'Release Test')
        self.git('config', 'user.email', 'release@example.test')
        self.git('config', 'commit.gpgsign', 'false')

    def git(self, *arguments):
        return subprocess.run(
            ['git', *arguments], cwd=self.root, env=self.environment,
            check=True, capture_output=True, encoding='utf-8', errors='replace'
        ).stdout.strip()

    def commit(self, subject, body=None):
        arguments = ['commit', '--allow-empty', '-m', subject]
        if body:
            arguments.extend(['-m', body])
        self.git(*arguments)
        return self.git('rev-parse', 'HEAD')

    def generate(self, tag, check=True):
        output = self.root / 'notes' / 'CHANGELOG.md'
        result = subprocess.run([
            sys.executable, str(SCRIPT), '--tag', tag,
            '--repository', 'example/email-reader-otg', '--output', str(output)
        ], cwd=self.root, env=self.environment, check=check,
            capture_output=True, encoding='utf-8', errors='replace')
        return output.read_text(encoding='utf-8') if check else result

    def test_first_release_includes_all_groups_scopes_and_breaking_changes(self):
        self.commit('feat(ui)!: 新增中文界面')
        self.commit('fix: 修复编码', 'BREAKING CHANGE: 调整配置格式')
        self.commit('build: 添加静态依赖')
        self.commit('misc: 自定义提交类型')
        other = self.commit('保留普通提交')
        self.git('tag', '-a', 'v1.0.0', '-m', '首个版本')
        notes = self.generate('v1.0.0')
        self.assertTrue(notes.startswith('# Changelog\n'))
        self.assertIn('## Feat:\n', notes)
        self.assertIn('**破坏性变更** **ui**: 新增中文界面', notes)
        self.assertIn('## Fix:\n\n- **破坏性变更** 修复编码', notes)
        self.assertIn('## Build:\n', notes)
        self.assertIn('## Other:\n', notes)
        self.assertIn('自定义提交类型', notes)
        self.assertIn('保留普通提交', notes)
        self.assertIn('/commit/' + other, notes)
        self.assertNotIn('## Docs:', notes)
        self.assertNotIn('/compare/', notes)

    def test_merged_commits_are_included_but_newer_and_unrelated_tags_are_excluded(self):
        self.commit('feat: 原始版本')
        self.git('tag', 'v1.0.0')
        self.git('checkout', '-b', 'feature')
        self.commit('feat(imap): 合并分支新增功能')
        self.git('checkout', 'main')
        self.commit('fix: 主分支修复')
        self.git('merge', '--no-ff', 'feature', '-m', '合并功能分支')
        self.git('tag', 'v2.0.0')
        self.commit('docs: 后续版本说明')
        self.git('tag', 'v3.0.0')
        self.git('checkout', '--orphan', 'unrelated')
        self.commit('feat: 不相关分支')
        self.git('tag', 'v1.9.0')
        self.git('checkout', 'main')
        notes = self.generate('v2.0.0')
        self.assertIn('合并分支新增功能', notes)
        self.assertIn('主分支修复', notes)
        self.assertIn('合并功能分支', notes)
        self.assertIn('/compare/v1.0.0...v2.0.0', notes)
        for excluded in ('原始版本', '后续版本说明', '不相关分支', 'v1.9.0', 'v3.0.0'):
            self.assertNotIn(excluded, notes)

    def test_previous_release_uses_numeric_version_order(self):
        self.commit('feat: 初始版本')
        self.git('tag', 'v1.2.0')
        self.commit('fix: 十次版本修复')
        self.git('tag', 'v1.10.0')
        self.commit('docs: 本次版本说明')
        self.git('tag', 'v1.11.0')
        notes = self.generate('v1.11.0')
        self.assertIn('/compare/v1.10.0...v1.11.0', notes)
        self.assertIn('本次版本说明', notes)
        self.assertNotIn('十次版本修复', notes)

    def test_empty_release_has_no_empty_groups(self):
        self.commit('feat: 初始化')
        self.git('tag', 'v1.0.0')
        self.git('tag', 'v1.0.1')
        notes = self.generate('v1.0.1')
        self.assertIn('此版本没有新增提交。', notes)
        self.assertNotIn('## ', notes)
        self.assertIn('/compare/v1.0.0...v1.0.1', notes)

    def test_invalid_tags_are_rejected(self):
        for tag in ('v01.0.0', 'v1.00.0', 'v1.0.01', 'v1.0', 'v1.0.0-beta', '1.0.0'):
            with self.subTest(tag=tag):
                result = self.generate(tag, check=False)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn('Expected a release tag', result.stderr)


if __name__ == '__main__':
    unittest.main()
