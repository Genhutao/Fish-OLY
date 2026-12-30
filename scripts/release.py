"""Assemble local, unsigned x64 test distributions from verified build outputs."""
import argparse
import gzip
import hashlib
import io
import os
from pathlib import Path, PurePosixPath
import subprocess
import tarfile
import zipfile

ROOT = Path(__file__).resolve().parent.parent
BIN = ROOT / 'bin'
OUT = BIN / 'release'
PREFIX = 'Fish-OLY-0.2.0'
DOCS = {
    'docs/' + name + '.md': ROOT / 'docs' / (name + '.md')
    for name in ['客户端构建与验证', '计费与支付接入', '部署与运维', '接口契约与同步', '验收报告']
}
DOCS.update({
    'deploy/' + p.name: p for p in (ROOT / 'deploy').iterdir()
    if p.name in ('olyd.service', 'server.env.example', 'Caddyfile')
})
DOCS['api/openapi.yaml'] = ROOT / 'api/openapi.yaml'
DOCS['internal/commerce/openapi.yaml'] = ROOT / 'internal/commerce/openapi.yaml'


def readme(windows):
    program = r'.\olyd.exe' if windows else './olyd'
    client = r'.\oly-persona.exe' if windows else './oly-persona'
    runtime = 'Microsoft Edge WebView2 Runtime' if windows else 'GTK 3、WebKitGTK 4.1 和图形桌面'
    return f"""Fish-OLY / OLY Persona 0.2.0
本地测试包 · {('Windows' if windows else 'Linux')} x64

1. 解压整个目录，选择有写入权限的位置。在终端进入该目录。
2. 运行 {program}。默认数据库是当前目录的 data/oly.db。
3. 浏览器打开 http://127.0.0.1:8787 并注册账号，或运行 {client}。
   原生客户端需要 {runtime}。
4. 连接已经部署好的服务时，运行 {client} -server https://oly.example.org 并替换成实际站点。
   多台设备必须使用同一个站点，才会共享数据。
5. 默认回复为示例。接入模型和收款服务前请先阅读 docs/部署与运维.md 和 docs/计费与支付接入.md。
6. 在终端按 Ctrl+C 停止服务。更新版本前请备份数据库，保留 data 目录。

{'' if windows else '虚拟机或旧显卡渲染异常时可运行 ./oly-persona-software。'}
此包没有预设账号、商户凭据或模型密钥。切勿把数据目录和配置密钥放到公开下载位置。
""".encode('utf-8-sig')


def payload(value):
    if isinstance(value, bytes):
        return value
    if value.is_symlink() or not value.resolve().is_relative_to(ROOT):
        raise ValueError(f'Unexpected path: {value}')
    return value.read_bytes()


def mode(name):
    return 0o755 if name.endswith(('.sh', 'gradlew')) or name in ('olyd', 'oly-persona', 'oly-persona-software') else 0o644


def write_zip(target, files):
    with zipfile.ZipFile(target, 'w') as archive:
        for name, value in sorted(files.items()):
            member = zipfile.ZipInfo(PREFIX + '/' + name)
            member.create_system = 3
            member.external_attr = (0o100000 | mode(name)) << 16
            member.compress_type = zipfile.ZIP_DEFLATED
            archive.writestr(member, payload(value))
    with zipfile.ZipFile(target) as archive:
        bad = archive.testzip()
        if bad or len(archive.infolist()) != len(files):
            raise ValueError(f'Invalid ZIP: {bad}')


def write_linux(target, files):
    with target.open('wb') as raw, gzip.GzipFile(filename='', fileobj=raw, mode='wb', mtime=0) as compressed:
        with tarfile.open(fileobj=compressed, mode='w') as archive:
            for name, value in sorted(files.items()):
                data = payload(value)
                member = tarfile.TarInfo(PREFIX + '/' + name)
                member.mode, member.size = mode(name), len(data)
                archive.addfile(member, io.BytesIO(data))
    with tarfile.open(target, 'r:gz') as archive:
        for name, value in files.items():
            member = archive.getmember(PREFIX + '/' + name)
            if member.mode != mode(name) or archive.extractfile(member).read() != payload(value):
                raise ValueError(f'Invalid tar entry: {name}')


def source_files():
    # New project sources can be packaged without changing the user's index.
    listing = subprocess.check_output(['git', 'ls-files', '--cached', '--others', '--exclude-standard', '-z'], cwd=ROOT)
    roots = {'.github', 'api', 'deploy', 'docs', 'frontend', 'internal', 'platform', 'scripts'}
    permitted = {'.go', '.sql', '.md', '.mod', '.sum', '.ts', '.tsx', '.js', '.json', '.yaml', '.yml',
                 '.mjs', '.css', '.png', '.svg', '.html', '.py', '.sh', '.ps1', '.desktop', '.java',
                 '.gradle', '.properties', '.xml', '.bat', '.service'}
    special = {'Dockerfile', '.dockerignore', '.gitattributes', '.gitignore', 'gradlew', 'Caddyfile',
               'server.env.example', 'gradle-wrapper.jar'}
    files = {}
    for entry in listing.split(b'\0'):
        if not entry:
            continue
        name = entry.decode('utf-8')
        rel = PurePosixPath(name)
        path = ROOT / name
        if not path.is_file():
            continue
        if (len(rel.parts) > 1 and rel.parts[0] not in roots) or (rel.suffix not in permitted and rel.name not in special):
            raise ValueError(f'Review unexpected source file before distributing: {name}')
        if rel.name in {'local.properties', 'server.env', '仓库连接信息.md'} or rel.name.startswith('.env'):
            raise ValueError(f'Local configuration must stay private: {name}')
        files[name] = path
    if not {'main.go', 'frontend/src/main.tsx', 'platform/android/gradlew', 'scripts/release.py'} <= set(files):
        raise ValueError('Source checkout incomplete')
    return files


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', action='store_true', help='Also include current non-ignored project sources')
    args = parser.parse_args()
    OUT.mkdir(parents=True, exist_ok=True)
    outputs = []
    def package(name, fn, inputs):
        file = OUT / (PREFIX + '-' + name)
        temporary = file.with_name(file.name + '.part')
        fn(temporary, inputs)
        os.replace(temporary, file)
        outputs.append(file)
    package('windows-amd64.zip', write_zip, {
        **DOCS, 'olyd.exe': BIN/'server/windows-amd64/olyd.exe', 'oly-persona.exe': BIN/'oly-persona.exe',
        '请先阅读.txt': readme(True),
    })
    package('linux-amd64.tar.gz', write_linux, {
        **DOCS, 'olyd': BIN/'server/linux-amd64/olyd', 'oly-persona': BIN/'oly-persona',
        'oly-persona-software': (ROOT/'platform/linux/oly-persona-software.sh').read_bytes().replace(b'\r\n', b'\n'),
        'oly-persona_0.2.0_amd64.deb': BIN/'oly-persona_0.2.0_amd64.deb', '请先阅读.txt': readme(False),
    })
    package('android-debug.apk', lambda path, src: path.write_bytes(payload(src)), BIN/'oly-persona-debug.apk')
    if args.source:
        package('source.zip', write_zip, source_files())
    rows = [hashlib.sha256(p.read_bytes()).hexdigest() + '  ' + p.name for p in outputs]
    (OUT/'SHA256SUMS.txt').write_bytes(('\n'.join(rows) + '\n').encode('ascii'))
    print('\n'.join(rows))


if __name__ == '__main__':
    main()
