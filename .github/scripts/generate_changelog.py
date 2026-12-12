"""Generate release notes from all commits since the previous reachable release."""
import argparse
from collections import defaultdict
import re
import subprocess
from pathlib import Path
from urllib.parse import quote, urlsplit


VERSION = re.compile(r'v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)')
CONVENTIONAL = re.compile(
    r'(?P<type>[a-zA-Z][a-zA-Z0-9-]*)(?:\((?P<scope>[^)\r\n]+)\))?'
    r'(?P<breaking>!)?:[ \t]+(?P<description>.+)'
)
GROUPS = ('fix', 'feat', 'perf', 'refactor', 'docs', 'test', 'build', 'ci', 'chore', 'style', 'revert', 'other')


def git(*arguments):
    return subprocess.run(
        ['git', '-c', 'i18n.logOutputEncoding=utf-8', *arguments],
        check=True, capture_output=True, encoding='utf-8', errors='replace'
    ).stdout


def version_number(tag):
    match = VERSION.fullmatch(tag)
    return tuple(int(part) for part in match.groups()) if match else None


def markdown(text):
    return re.sub(r'([\\`*{}\[\]<>()_])', r'\\\1', text)


def generate(tag, repository, server_url):
    current_version = version_number(tag)
    if current_version is None:
        raise ValueError('Expected a release tag such as v1.0.0 without leading zeros')
    if not re.fullmatch(r'[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+', repository):
        raise ValueError('Expected a GitHub repository in owner/name format')
    server = urlsplit(server_url)
    if server.scheme not in ('https', 'http') or not server.netloc or server.query or server.fragment:
        raise ValueError('Expected an HTTP(S) GitHub server URL')
    repository_url = server_url.rstrip('/') + '/' + repository
    current_commit = git('rev-parse', '--verify', tag + '^{commit}').strip()
    candidates = []
    for candidate in git('tag', '--merged', current_commit).splitlines():
        number = version_number(candidate)
        if number is not None and number < current_version:
            candidates.append((number, candidate))
    previous = max(candidates)[1] if candidates else None
    commit_range = previous + '..' + tag if previous else tag
    fields = git('log', '--reverse', '--topo-order', '--format=%H%x00%s%x00%b', '-z', commit_range).split('\0')
    if fields[-1] == '':
        fields.pop()
    if len(fields) % 3:
        raise ValueError('Unexpected git log record format')

    grouped = defaultdict(list)
    for index in range(0, len(fields), 3):
        commit, subject, body = fields[index:index + 3]
        match = CONVENTIONAL.fullmatch(subject)
        group = 'other'
        description = markdown(subject)
        breaking = bool(re.search(r'^BREAKING[ -]CHANGE:', body, re.MULTILINE))
        if match:
            kind = match['type'].lower()
            if kind in GROUPS and kind != 'other':
                group = kind
                description = markdown(match['description'])
                if match['scope']:
                    description = '**' + markdown(match['scope']) + '**: ' + description
            breaking = breaking or bool(match['breaking'])
        if breaking:
            description = '**破坏性变更** ' + description
        grouped[group].append('- ' + description + ' ([' + commit[:7] + '](' + repository_url + '/commit/' + commit + '))')

    lines = ['# Changelog', '', '版本：`' + tag + '`', '']
    for group in GROUPS:
        if grouped[group]:
            lines.extend(['## ' + group.capitalize() + ':', '', *grouped[group], ''])
    if not fields:
        lines.extend(['此版本没有新增提交。', ''])
    if previous:
        comparison = repository_url + '/compare/' + quote(previous, safe='') + '...' + quote(tag, safe='')
        lines.extend(['[完整版本对比：' + previous + ' → ' + tag + '](' + comparison + ')', ''])
    return '\n'.join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tag', required=True)
    parser.add_argument('--repository', required=True, help='GitHub owner/name')
    parser.add_argument('--server-url', default='https://github.com')
    parser.add_argument('--output', type=Path, default=Path('CHANGELOG.md'))
    args = parser.parse_args()
    try:
        changelog = generate(args.tag, args.repository, args.server_url)
    except (ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, str(error) + '\n')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(changelog, encoding='utf-8')
    print('Generated ' + str(args.output) + ' for ' + args.tag)


if __name__ == '__main__':
    main()
