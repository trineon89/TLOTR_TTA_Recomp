"""Player-facing migration and timing regression checks; no game data required."""
import contextlib
import json
import os
import re
import sys
import tempfile
import io
import subprocess
import tarfile
import unittest
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import apply_update
import make_release
import make_build_kit
import tta_build
from unittest.mock import patch
from types import SimpleNamespace

REQUIRED = (
    'TTA Launcher.exe', 'README.txt', 'CHANGELOG.md', 'recomplauncher.json', 'LICENSES/TMB_Recomp/LICENSE',
    'LICENSES/BozoEngine/LICENSE', 'LICENSES/TLOTR_TTA_Recomp/LICENSE', 'source/VERSION', 'source/release.ini', 'kit/kit_manifest.json',
    'kit/python/python.exe', 'source/tools/tta_build.py', 'source/BozoEngine/CMakeLists.txt',
    'kit/deps/sdl3-src/CMakeLists.txt', 'kit/deps/imgui-src/imgui.cpp',
)


class ReleaseTests(unittest.TestCase):
    def test_retry_drops_failed_feature_checks_after_toolchain_relocation_changes(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            cache = root / 'CMakeCache.txt'
            cache.write_text('CMAKE_HOME_DIRECTORY:INTERNAL=' + tta_build.ROOT +
                             '\nBOZO_ENGINE_DIR:PATH=engine\nHAVE_XINPUT_H:INTERNAL=\n', encoding='utf-8')
            (root / 'CMakeFiles').mkdir()
            (root / 'CMakeFiles/old-check').write_bytes(b'failed check')
            stamp = root / '.tta-toolchain-key'
            stamp.write_text('before relocation fix', encoding='utf-8')
            build = tta_build.Build.__new__(tta_build.Build)
            build.cmake_build = folder
            build.disc_dir = folder
            build.game = folder
            build.args = SimpleNamespace(build_type='Release', debug_info='no')
            build.ffmpeg_root = folder
            build.toolchain_key = lambda: 'relocated compiler'
            build.tool = lambda name: name
            build.elf = lambda: str(root / 'own-elf')
            build.fetch_args = lambda: []
            def configure(_command):
                self.assertFalse(cache.exists())
                self.assertFalse((root / 'CMakeFiles').exists())
            build.run = configure
            build.step_configure()
            self.assertEqual(stamp.read_text(encoding='utf-8').strip(), 'relocated compiler')


    def test_source_export_drains_archive_padding_before_waiting(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            archive = base / 'source.tar'
            content = b'native source archive\n'
            with tarfile.open(archive, 'w') as tar:
                entry = tarfile.TarInfo('source.txt')
                entry.size = len(content)
                tar.addfile(entry, io.BytesIO(content))
            producer = base / 'producer.py'
            producer.write_text('import sys\nfrom pathlib import Path\n'
                                'sys.stdout.buffer.write(Path(sys.argv[1]).read_bytes())\n'
                                'sys.stdout.buffer.write(bytes(1048576))\n', encoding='utf-8')
            command = [sys.executable, str(producer), str(archive)]
            code = ('import sys; sys.path.insert(0, %r); import make_release; '
                    'make_release.extract_tar_stream(%r, %r, %r)' %
                    (str(ROOT / 'tools'), command, str(base / 'out'), folder))
            subprocess.run([sys.executable, '-c', code], check=True, timeout=15)
            self.assertEqual((base / 'out/source.txt').read_bytes(), content)


    def test_source_cleanup_cannot_escape_the_installation(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder) / 'source'
            root.mkdir()
            outside = Path(folder) / 'outside'
            outside.mkdir()
            (outside / 'keep.txt').write_bytes(b'outside source')
            (root / 'release_files.txt').write_text('../outside/keep.txt\n', encoding='utf-8')
            with patch.object(tta_build, 'ROOT', str(root)), self.assertRaises(tta_build.BuildError):
                tta_build.remove_stale_sources()
            self.assertEqual((outside / 'keep.txt').read_bytes(), b'outside source')


    def test_update_removes_the_retired_source_component_and_keeps_player_data(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder) / 'source'
            root.mkdir()
            (root / 'release_files.txt').write_text('tools/kept.py\n', encoding='utf-8')
            for name in ('tools/kept.py', 'tools/removed.py', 'PS2Recomp/runtime.cpp', 'PS2Recomp/__pycache__/old.pyc',
                         'custom/untouched.txt', 'game/save.dat'):
                file = root / name
                file.parent.mkdir(parents=True, exist_ok=True)
                file.write_bytes(b'preserve or retire by ownership')
            with patch.object(tta_build, 'ROOT', str(root)):
                tta_build.remove_stale_sources()
            self.assertFalse((root / 'PS2Recomp').exists())
            self.assertFalse((root / 'tools/removed.py').exists())
            for name in ('tools/kept.py', 'custom/untouched.txt', 'game/save.dat'):
                self.assertEqual((root/name).read_bytes(), b'preserve or retire by ownership')


    def test_update_never_follows_a_source_directory_link(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder) / 'source'
            external = Path(folder) / 'external'
            root.mkdir()
            external.mkdir()
            (root / 'tools').mkdir()
            (root / 'release_files.txt').write_text('tools/kept.py\n', encoding='utf-8')
            (external / 'keep.txt').write_bytes(b'outside source')
            if sys.platform == 'win32':
                import _winapi
                _winapi.CreateJunction(str(external), str(root / 'PS2Recomp'))
                _winapi.CreateJunction(str(external), str(root / 'tools/linked'))
            else:
                (root / 'PS2Recomp').symlink_to(external, target_is_directory=True)
                (root / 'tools/linked').symlink_to(external, target_is_directory=True)
            with patch.object(tta_build, 'ROOT', str(root)):
                tta_build.remove_stale_sources()
            self.assertEqual((external / 'keep.txt').read_bytes(), b'outside source')
            self.assertFalse((root / 'PS2Recomp').exists())
            self.assertTrue((root / 'tools/linked').exists())


    def test_engine_is_a_pinned_release(self):
        # BozoEngine comes from its releases (cmake/bozo_engine.json, fetched by cmake/bozo_engine_fetch.cmake), no
        # longer from a submodule.
        self.assertFalse((ROOT / '.gitmodules').exists())
        pin = json.loads((ROOT / 'cmake/bozo_engine.json').read_text(encoding='utf-8'))
        self.assertRegex(pin['version'], r'^[0-9]+\.[0-9]+\.[0-9]+$')
        self.assertRegex(pin['sha256'], r'^[0-9a-f]{64}$')
        fetch = (ROOT / 'cmake/bozo_engine_fetch.cmake').read_text(encoding='utf-8')
        self.assertIn('EXPECTED_HASH SHA256=${bozo_engine_sha256}', fetch)
        self.assertIn('/BozoEngine/', (ROOT / '.gitignore').read_text(encoding='utf-8').splitlines())


    def test_release_rejects_game_executables(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'bad.zip'
            with zipfile.ZipFile(path, 'w') as archive:
                for name in REQUIRED:
                    archive.writestr('TLOTR_TTA_Recomp_Bozo/' + name, b'fixture')
                archive.writestr('TLOTR_TTA_Recomp_Bozo/source/hidden.dat', b'\x7fELF' + b'\0' * 100)
            self.assertTrue(any('an ELF file' in error for error in make_release.verify_zip(path)))


class SourceTimesTests(unittest.TestCase):
    """settle_source_times (DC_Recomp#60): a release unzipped by hand, dated at its commit's UTC time read as local."""

    @staticmethod
    def release_source(folder, files):
        root = Path(folder) / 'source'
        for name, data in files.items():
            (root / name).parent.mkdir(parents=True, exist_ok=True)
            (root / name).write_bytes(data)
        (root / 'release_files.txt').write_text(''.join(n + '\n' for n in sorted(files)) + 'release_files.txt\n',
                                                encoding='utf-8')
        return root

    @staticmethod
    def date(root, ns):
        for p in root.rglob('*'):
            if p.is_file():
                os.utime(p, ns=(ns, ns))

    def settle(self, root, out, now, kit=None):
        with patch.object(tta_build, 'ROOT', str(root)), contextlib.redirect_stdout(io.StringIO()):
            tta_build.settle_source_times(str(out), kit, now_ns=now)

    def test_source_dated_in_the_future_is_dated_now(self):
        now = 1_800_000_000 * 10**9
        with tempfile.TemporaryDirectory() as folder:
            root = self.release_source(folder, {'CMakeLists.txt': b'project', 'runtime/a.cpp': b'a'})
            kit = Path(folder) / 'kit'
            (kit / 'deps/sdl3-src').mkdir(parents=True)
            (kit / 'deps/sdl3-src/CMakeLists.txt').write_bytes(b'sdl')
            module = kit / 'ucrt64/share/cmake/Modules/FindPython.cmake'  # build.ninja's input too
            module.parent.mkdir(parents=True)
            module.write_bytes(b'module')
            self.date(root, now + 3 * 3600 * 10**9)
            self.date(kit, now + 3 * 3600 * 10**9)
            out = Path(folder) / 'build'
            out.mkdir()
            self.settle(root, out, now, str(kit))
            for p in (root / 'CMakeLists.txt', root / 'runtime/a.cpp', kit / 'deps/sdl3-src/CMakeLists.txt', module):
                self.assertEqual(p.stat().st_mtime_ns, now)
            record = json.loads((out / tta_build.SOURCE_TIMES).read_text(encoding='utf-8'))
            self.assertIn('source/runtime/a.cpp', record)
            self.assertIn('deps/sdl3-src/CMakeLists.txt', record)

    def test_first_build_keeps_past_times(self):
        now = 1_800_000_000 * 10**9
        with tempfile.TemporaryDirectory() as folder:
            root = self.release_source(folder, {'runtime/a.cpp': b'a'})
            self.date(root, now - 10**12)
            out = Path(folder) / 'build'
            out.mkdir()
            self.settle(root, out, now)
            self.assertEqual((root / 'runtime/a.cpp').stat().st_mtime_ns, now - 10**12)

    def test_update_dates_changed_files_now_and_restores_unchanged_ones(self):
        # An update unzipped over a game built after the update's commit: its files are older than the build's.
        built, commit, now = 1_800_000_000 * 10**9, 1_799_990_000 * 10**9, 1_800_100_000 * 10**9
        with tempfile.TemporaryDirectory() as folder:
            root = self.release_source(folder, {'runtime/same.cpp': b'same', 'runtime/fixed.cpp': b'old'})
            self.date(root, built - 10**12)
            out = Path(folder) / 'build'
            out.mkdir()
            self.settle(root, out, built)
            (root / 'runtime/fixed.cpp').write_bytes(b'new')
            (root / 'runtime/added.cpp').write_bytes(b'added')
            with open(root / 'release_files.txt', 'a', encoding='utf-8') as f:
                f.write('runtime/added.cpp\n')
            self.date(root, commit)
            self.settle(root, out, now)
            self.assertEqual((root / 'runtime/same.cpp').stat().st_mtime_ns, built - 10**12)
            self.assertEqual((root / 'runtime/fixed.cpp').stat().st_mtime_ns, now)
            self.assertEqual((root / 'runtime/added.cpp').stat().st_mtime_ns, now)

    def test_update_without_a_record_over_a_build_rebuilds_everything(self):
        # 0.1.5 and earlier wrote no record: an update over their build cannot tell what changed.
        commit, now = 1_799_990_000 * 10**9, 1_800_100_000 * 10**9
        with tempfile.TemporaryDirectory() as folder:
            root = self.release_source(folder, {'runtime/a.cpp': b'a'})
            self.date(root, commit)
            out = Path(folder) / 'build'
            (out / 'build').mkdir(parents=True)
            (out / 'build/build.ninja').write_bytes(b'')
            self.settle(root, out, now)
            self.assertEqual((root / 'runtime/a.cpp').stat().st_mtime_ns, now)

    def test_second_run_reads_nothing_again(self):
        # The record holds the time the file system kept (NTFS rounds to 100 ns), so a rerun recognises its own work.
        now = 1_800_000_000 * 10**9 + 12_345  # not a multiple of 100 ns
        with tempfile.TemporaryDirectory() as folder:
            root = self.release_source(folder, {'runtime/a.cpp': b'a'})
            self.date(root, now + 10**12)
            out = Path(folder) / 'build'
            out.mkdir()
            self.settle(root, out, now)
            with patch.object(tta_build, 'sha1_file', side_effect=AssertionError('read again')):
                self.settle(root, out, now + 10**9)

    def test_checkout_is_left_alone(self):
        now = 1_800_000_000 * 10**9
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder) / 'source'
            root.mkdir()
            (root / 'CMakeLists.txt').write_bytes(b'project')
            os.utime(root / 'CMakeLists.txt', ns=(now + 10**12, now + 10**12))
            self.settle(root, Path(folder), now)
            self.assertEqual((root / 'CMakeLists.txt').stat().st_mtime_ns, now + 10**12)
            self.assertFalse((Path(folder) / tta_build.SOURCE_TIMES).exists())


    def linux_release(self, folder, extra=()):
        stage = Path(folder) / 'stage'
        for name in make_release.LINUX_REQUIRED:
            file = stage / name
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_bytes(b'\x7fELF launcher' if name == 'tta-launcher' else b'version = 0.1.1\n')
        (stage / 'tta-launcher').chmod(0o755)
        for name, data in extra:
            (stage / name).parent.mkdir(parents=True, exist_ok=True)
            (stage / name).write_bytes(data)
        path = Path(folder) / 'TLOTR_TTA_Recomp-0.1.1-linux.tar.gz'
        make_release.tar_dir(str(stage), str(path), 'TLOTR_TTA_Recomp_Bozo', 1700000000)
        return path

    def test_linux_release_has_one_folder_the_launcher_and_no_other_elf(self):
        with tempfile.TemporaryDirectory() as folder:
            good = self.linux_release(folder)
            self.assertEqual(make_release.verify_tar(str(good)), [])
            with tarfile.open(good) as tf:
                if sys.platform != 'win32':
                    self.assertEqual(tf.getmember('TLOTR_TTA_Recomp_Bozo/tta-launcher').mode, 0o755)
                self.assertEqual(tf.getmember('TLOTR_TTA_Recomp_Bozo/README.txt').mode, 0o644)
            bad = self.linux_release(folder, [('source/tool', b'\x7fELF other'), ('game/SLUS_210.27', b'x')])
            problems = make_release.verify_tar(str(bad))
            self.assertTrue(any('source/tool: an ELF file' in p for p in problems), problems)
            self.assertTrue(any('SLUS_210.27' in p for p in problems), problems)

    def test_linux_release_is_reproducible(self):
        with tempfile.TemporaryDirectory() as a, tempfile.TemporaryDirectory() as b:
            self.assertEqual(self.linux_release(a).read_bytes(), self.linux_release(b).read_bytes())

    def test_update_installs_a_linux_release_with_its_launcher_executable(self):
        with tempfile.TemporaryDirectory() as folder:
            path = self.linux_release(folder)
            make_release.write_sha256(str(path))
            install = Path(folder) / 'install'
            (install / 'game').mkdir(parents=True)
            (install / 'game/keep.txt').write_bytes(b'player')
            out = subprocess.run([sys.executable, '-I', str(ROOT / 'tools/apply_update.py'), '--zip', str(path),
                                  '--sha256', str(path) + '.sha256', '--version', '0.1.1', '--install', str(install),
                                  '--keep-zip'], stdout=subprocess.PIPE, universal_newlines=True)
            self.assertEqual(out.returncode, 0, out.stdout)
            self.assertIn('done 0.1.1', out.stdout)
            self.assertTrue(os.access(install / 'tta-launcher', os.X_OK) or sys.platform == 'win32')
            self.assertEqual((install / 'game/keep.txt').read_bytes(), b'player')

    def test_update_refuses_a_link_in_a_linux_release(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'linked.tar.gz'
            with tarfile.open(path, 'w:gz') as tf:
                link = tarfile.TarInfo('TLOTR_TTA_Recomp_Bozo/source/escape')
                link.type, link.linkname = tarfile.SYMTYPE, '/etc'
                tf.addfile(link)
            with self.assertRaises(apply_update.UpdateError):
                apply_update.Archive(str(path))


class LinuxBuildTests(unittest.TestCase):
    def test_missing_tools_are_named_with_the_distribution_command(self):
        with patch.object(tta_build.shutil, 'which', lambda name, **_k: None if name == 'ninja' else '/usr/bin/' + name), \
                patch.object(tta_build.subprocess, 'run', lambda cmd, **_k: SimpleNamespace(
                    returncode=1 if cmd[-1] in ('libavutil', 'x11', 'wayland-client') else 0)):
            missing = tta_build.linux_missing()
        self.assertEqual(missing, ['ninja', 'FFmpeg (libavutil)', 'X11 or Wayland (x11 or wayland-client)'])
        with patch.object(tta_build, 'linux_family', lambda: 'fedora'):
            self.assertIn('sudo dnf install', tta_build.linux_missing_message(missing))
        with patch.object(tta_build, 'linux_family', lambda: None):
            self.assertIn('sudo apt install', tta_build.linux_missing_message(missing))

    def test_a_linux_kit_gives_the_libraries_sources_and_keeps_the_system_toolchain(self):
        with tempfile.TemporaryDirectory() as folder:
            kit = Path(folder) / 'kit'
            (kit / 'deps').mkdir(parents=True)
            (kit / 'kit_manifest.json').write_text('{"platform": "linux"}')
            args = SimpleNamespace(out=str(Path(folder) / 'out'), game=None, toolchain=None, fetch_cache=None,
                                   debug_info=None, kit=str(kit), no_kit=False)
            build = tta_build.Build(args)
            self.assertEqual(build.kit, str(kit))
            self.assertIsNone(args.toolchain)
            self.assertIsNone(build.ffmpeg_root)
            self.assertEqual(args.fetch_cache, str(kit / 'deps'))


class DiscBuildTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tta_build.load_engine()

    def test_a_modified_executable_is_rejected(self):
        import hashlib
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            for name in tta_build.DISC_HASHES:
                (root / name).write_bytes(name.encode())
            hashes = {n: hashlib.sha1((root/n).read_bytes()).hexdigest() for n in tta_build.DISC_HASHES}
            b = tta_build.Build.__new__(tta_build.Build)
            b.args = SimpleNamespace(disc=folder)
            with patch.object(tta_build, 'DISC_HASHES', hashes):
                b.step_verify()
                (root/tta_build.ELF_NAME).write_bytes(b'modified')
                with self.assertRaisesRegex(tta_build.BuildError, tta_build.ELF_NAME): b.step_verify()

    def test_only_required_disc_inputs_are_extracted(self):
        for name in tta_build.DISC_FILES: self.assertTrue(tta_build.Build.wanted(name.lower()))
        for name in ('DATA/GAME/GLOBSCEN.SCP', 'DATA/GAME/E01C/E01C01.SCP', 'data/game/e03c/e03c03.scp'):
            self.assertTrue(tta_build.Build.wanted(name), name)
        for name in ('save.dat', 'DATA/GAME/GLOBSCEN.SAS', 'DATA/MOVIES/LOGO/LOGO.PS2', '../SLUS_210.27',
                     'MODULES/UNUSED.IRX', 'DATA/GAME/E01C/X/DEEP.SCP'):
            self.assertFalse(tta_build.Build.wanted(name), name)

    def test_same_sized_old_image_is_replaced(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            selected = root / 'selected.iso'; selected.write_bytes(b'new image')
            game = root / 'game'; game.mkdir()
            (game/'disc.iso').write_bytes(b'old image')
            disc = SimpleNamespace(image=SimpleNamespace(size=2048, sector_size=2048), close=lambda: None)
            b = tta_build.Build.__new__(tta_build.Build); b.game = str(game)
            with patch.object(tta_build.ps2_disc, 'Disc', return_value=disc): b.place_image(str(selected))
            self.assertEqual((game/'disc.iso').read_bytes(), b'new image')

    def test_archive_requires_tmb_attribution_and_version(self):
        with tempfile.TemporaryDirectory() as folder:
            p = Path(folder)/'release.zip'
            with zipfile.ZipFile(p,'w') as z:
                for name in REQUIRED: z.writestr('TLOTR_TTA_Recomp_Bozo/'+name,b'fixture')
            self.assertEqual(make_release.verify_zip(p), [])
            with zipfile.ZipFile(p,'a') as z: z.writestr('TLOTR_TTA_Recomp_Bozo/source/E01C01.SCP',b'game')
            self.assertTrue(any('E01C01.SCP' in e for e in make_release.verify_zip(p)))

def small_iso(path, files):
    """An ISO9660 image of these root files (name -> bytes), as much of one as BozoEngine's disc reader needs."""
    import struct
    both = lambda n: struct.pack('<I', n) + struct.pack('>I', n)  # noqa: E731

    def record(name, lba, size, folder=False):
        body = both(lba) + both(size) + bytes((104, 9, 24, 1, 20, 19, 0)) + bytes((2 if folder else 0, 0, 0)) + \
            struct.pack('<H', 1) + struct.pack('>H', 1) + bytes((len(name),)) + name
        body += b'\0' * (len(body) % 2)
        return bytes((len(body) + 2, 0)) + body

    root, lba, listing, data = 18, 19, b'', b''
    for name, content in files.items():
        listing += record(name.encode() + b';1', lba, len(content))
        data += content + b'\0' * (-len(content) % 2048)
        lba += (len(content) + 2047) // 2048
    listing = record(b'\0', root, 2048, True) + record(b'\1', root, 2048, True) + listing
    pvd = bytearray(2048)
    pvd[0:7] = b'\x01CD001\x01'
    pvd[80:88] = both(lba)
    pvd[128:132] = struct.pack('<H', 2048) + struct.pack('>H', 2048)
    pvd[156:190] = record(b'\0', root, 2048, True)
    end = bytearray(2048)
    end[0:7] = b'\xffCD001\x01'
    Path(path).write_bytes(b'\0' * 2048 * 16 + bytes(pvd) + bytes(end) + listing.ljust(2048, b'\0') + data)


class ReleaseDetectionTests(unittest.TestCase):
    """The USA and German discs told apart by the executable they boot, on images made here."""
    @classmethod
    def setUpClass(cls):
        tta_build.load_engine()

    def image(self, folder, elf, content=None):
        path = Path(folder) / (elf + '.iso')
        small_iso(path, {'SYSTEM.CNF': b'BOOT2 = cdrom0:\\%s;1\r\nVER = 1.00\r\n' % elf.encode(),
                         elf: elf.encode() if content is None else content})
        return str(path)

    def check(self, path, **options):
        import hashlib
        out = io.StringIO()
        hashes = {elf: hashlib.sha1(elf.encode()).hexdigest() for elf in tta_build.RELEASES}
        with patch.object(tta_build, 'DISC_HASHES', hashes), contextlib.redirect_stdout(out):
            code = tta_build.check_disc(path, **options)
        return code, out.getvalue().strip().splitlines()[-1]

    def test_usa_disc_is_accepted_as_before(self):
        with tempfile.TemporaryDirectory() as folder:
            self.assertEqual(self.check(self.image(folder, 'SLUS_210.27')), (0, 'OK USA disc (SLUS-21027)'))

    def test_german_disc_is_recognised_but_not_built(self):
        with tempfile.TemporaryDirectory() as folder:
            image = self.image(folder, 'SLES_528.03')
            code, line = self.check(image)
            self.assertEqual(code, 1)
            self.assertIn('ERROR verify German disc (SLES-52803) recognised, but not playable yet', line)
            self.assertEqual(self.check(image, allow_unported=True), (0, 'OK German disc (SLES-52803)'))
            (Path(folder) / 'SLES_528.03').write_bytes(b'SLES_528.03')
            self.assertEqual(self.check(folder, allow_unported=True), (0, 'OK German disc (SLES-52803)'))

    def test_modified_and_other_discs_are_refused(self):
        with tempfile.TemporaryDirectory() as folder:
            for elf in tta_build.RELEASES:
                code, line = self.check(self.image(folder, elf, b'modified'), allow_unported=True)
                self.assertEqual(code, 1)
                self.assertIn('%s is not the original' % elf, line)
                self.assertIn('SHA-1', line)
            code, line = self.check(self.image(folder, 'SLES_999.99'))
            self.assertEqual(code, 1)
            self.assertIn('boots SLES_999.99: not The Third Age', line)

    def test_releases_never_share_work_folders_or_symbol_maps(self):
        args = SimpleNamespace(game=None, toolchain=None, fetch_cache=None, debug_info=None, kit=None, no_kit=True)
        with tempfile.TemporaryDirectory() as folder:
            args.out = folder
            build = tta_build.Build(args)
            usa = (build.disc_dir, build.cmake_build, build.elf())
            self.assertEqual(usa, tuple(str(Path(folder) / p) for p in ('disc', 'build', 'disc/SLUS_210.27')))
            build.use_release(tta_build.GERMANY)
            self.assertFalse(set(usa) & {build.disc_dir, build.cmake_build, build.elf()})
        self.assertEqual(len({r.symbols for r in tta_build.RELEASES.values()}), len(tta_build.RELEASES))
        for release in tta_build.RELEASES.values():
            if release.ported:
                self.assertTrue((ROOT / 'recomp' / release.symbols).is_file(), release.symbols)

    def test_the_game_and_the_launcher_know_every_release(self):
        for source in ('runtime/tta_main.cpp', 'launcher/src/main.cpp', 'scripts/common.sh'):
            text = (ROOT / source).read_text(encoding='utf-8')
            for release in tta_build.RELEASES.values():
                self.assertIn(release.elf, text, source)
        # The launcher's plain words for a refused release hang on this phrase.
        self.assertIn('"not playable yet"', (ROOT / 'launcher/src/main.cpp').read_text(encoding='utf-8'))


class ResumeTests(unittest.TestCase):
    def test_deleted_game_assets_force_staging_again(self):
        with tempfile.TemporaryDirectory() as folder:
            b = tta_build.Build.__new__(tta_build.Build)
            b.game = b.cmake_build = b.disc_dir = folder
            self.assertFalse(b.outputs_present('stage'))
            for name in ('tta'+tta_build.EXE, tta_build.ELF_NAME, 'tta_symbols.txt', 'textures/index.txt', 'meshes/index.txt'):
                p = Path(folder)/name; p.parent.mkdir(parents=True,exist_ok=True); p.write_bytes(b'fixture')
            self.assertTrue(b.outputs_present('stage'))
            (Path(folder)/'meshes/index.txt').unlink()
            self.assertFalse(b.outputs_present('stage'))

class CleanEnvironmentTests(unittest.TestCase):
    def test_windows_system_variables_survive_uppercase_keys(self):
        import os
        values = {'SYSTEMROOT':r'C:\Windows','WINDIR':r'C:\Windows','COMSPEC':r'C:\Windows\System32\cmd.exe',
                  'PATH':r'C:\msys64\ucrt64\bin','MSYSTEM':'UCRT64'}
        for clean in (make_release.clean_env, make_build_kit.clean_env):
            with patch.dict(os.environ,values,clear=True): env = clean()
            for name in ('SYSTEMROOT','WINDIR','COMSPEC'): self.assertEqual(env[name],values[name])
            self.assertNotIn('MSYSTEM',env)
            self.assertNotIn('msys64',env['PATH'])

class RecompLauncherTests(unittest.TestCase):
    """recomplauncher.json (RecompLauncher's manifest, recomplauncher.com/sdk) and what it runs."""

    def manifest(self):
        return json.loads((ROOT / 'recomplauncher.json').read_text(encoding='utf-8'))

    def test_progress_lines_follow_the_steps(self):
        self.assertEqual(tta_build.progress_line(('PROGRESS', 'verify', '1/8', 'Checking the disc')),
                         'progress 0.000 Checking the disc')
        before = sum(tta_build.STEP_WEIGHTS[s] for s in tta_build.STEPS[:tta_build.STEPS.index('packs')])
        half = (before + tta_build.STEP_WEIGHTS['packs'] / 2) / sum(tta_build.STEP_WEIGHTS.values())
        self.assertEqual(tta_build.progress_line(('PERCENT', 'packs', 50)),
                         'progress %.3f Converting textures and meshes (50%%)' % half)
        for other in (('SKIP', 'verify', '1/8'), ('DONE', 'stage', '8/8', 1.0), ('INFO', 'total', '1 s'),
                      ('ERROR', 'compile', 'x')):
            self.assertIsNone(tta_build.progress_line(other))
        self.assertEqual(set(tta_build.STEP_WEIGHTS), set(tta_build.STEPS))
        shares = []
        for step in tta_build.STEPS:
            for parts in (('PROGRESS', step, '', ''), ('PERCENT', step, 37), ('PERCENT', step, 100)):
                shares.append(float(tta_build.progress_line(parts).split()[1]))
        self.assertEqual(shares, sorted(shares))
        self.assertTrue(0 <= shares[0] and shares[-1] < 1)

    def test_a_missing_disc_says_why_and_an_earlier_build_keeps_one(self):
        with tempfile.TemporaryDirectory() as folder:
            def run(*extra):
                return subprocess.run([sys.executable, '-I', '-X', 'utf8', str(ROOT / 'tools' / 'tta_build.py'),
                                       '--out', str(Path(folder) / 'build'), '--game', str(Path(folder) / 'game')]
                                      + list(extra), capture_output=True, text=True, encoding='utf-8')
            r = run('--progress-lines')
            self.assertEqual(r.returncode, 1)
            self.assertIn('ERROR verify no disc image given', r.stdout.strip().splitlines()[-1])
            # No --disc: the disc image an earlier build kept in the game folder (keeps_copy). Here it is not a disc.
            (Path(folder) / 'game').mkdir()
            (Path(folder) / 'game' / 'disc.iso').write_bytes(b'\0' * 65536)
            r = run('--check')
            self.assertEqual(r.returncode, 1)
            self.assertIn('ERROR verify', r.stdout)
            self.assertNotIn('no disc image given', r.stdout)

    def test_manifest_runs_what_the_release_ships(self):
        m = self.manifest()
        self.assertEqual(m['format'], 1)
        disc = m['inputs'][0]
        self.assertEqual(disc['id'], 'game')
        self.assertEqual(disc['check']['iso9660'], tta_build.ELF_NAME)
        self.assertEqual(disc['check']['ids'], ['SLUS-21027'])
        # Redump's The Lord of the Rings: The Third Age (USA), SLUS-21027 v1.00: its one dump, a DVD-5
        # (redump.org/disc/31285).
        self.assertEqual(disc['dumps'], [{'name': 'USA', 'size': 4595777536, 'crc32': '1f88b077'}])
        prepare, start = m['prepare'], m['start']
        # Windows: the kit's Python; Linux: kit/python3, the system's (the first that exists runs).
        self.assertEqual(prepare['program'], ['kit/python/python.exe', 'kit/python3'])
        self.assertIn('kit/python/python.exe', REQUIRED)
        self.assertIn('kit/python3', make_release.LINUX_REQUIRED)
        self.assertTrue(make_release.LINUX_PYTHON3.startswith('#!/bin/sh'))
        self.assertIn('{install}/source/tools/tta_build.py', prepare['args'])
        self.assertIn('source/tools/tta_build.py', REQUIRED)
        # The disc as one argument: RecompLauncher leaves it out when the player's copy is gone (keeps_copy).
        self.assertTrue(prepare['keeps_copy'])
        self.assertEqual([a for a in prepare['args'] if '{input:game}' in a], ['--disc={input:game}'])
        help_text = subprocess.run([sys.executable, '-I', str(ROOT / 'tools' / 'tta_build.py'), '--help'],
                                   capture_output=True, text=True, check=True).stdout
        for flag in (a.split('=', 1)[0] for a in prepare['args'] if a.startswith('--')):
            self.assertIn(flag, help_text)
        self.assertIn('--progress-lines', prepare['args'])
        self.assertEqual(prepare['done'], ['{install}/game/built_from.ini'])
        self.assertEqual(start['program'], ['game/' + tta_build.GAME_EXE + '.exe', 'game/' + tta_build.GAME_EXE])
        self.assertEqual(set(m['system']), {'windows', 'linux'})
        # TTA's cards are not in the user folder (SDL_GetPrefPath: %APPDATA%\TheBozos\The Third Age\cards), so
        # --card-dir puts them in RecompLauncher's {data} with the rest.
        self.assertEqual(start['args'], ['--elf', '{install}/game/' + tta_build.ELF_NAME, '--iso',
                                         '{install}/game/disc.iso', '--card-dir', '{data}/cards'])
        self.assertIn('"--card-dir"', (ROOT / 'runtime' / 'tta_main.cpp').read_text(encoding='utf-8'))
        # Everything else the game writes (settings, logs, save states) in RecompLauncher's {data}.
        self.assertEqual(start['env'], {'PS2X_USER_DIR': '{data}'})
        self.assertEqual(m['saves'], ['{data}/cards/mc0', '{data}/cards/mc1'])

    def test_settings_are_keys_the_game_reads(self):
        m = self.manifest()
        self.assertEqual(m['config'], [{'format': 'ini', 'file': [{'path': '{data}/video.ini'}]},
                                       {'id': 'port', 'format': 'ini', 'file': [{'path': '{data}/tta.ini'}]}])
        # video.ini: the engine's window settings, in [video]; tta.ini: TTA's own (widescreen, skip_logos), no section.
        engine = (ROOT / 'BozoEngine' / 'runtime' / 'app' / 'video_settings.cpp').read_text(encoding='utf-8')
        port = (ROOT / 'runtime' / 'tta_main.cpp').read_text(encoding='utf-8')
        written = {'main': set(re.findall(r'<< "([a-z_]+) = "', engine)),
                   'port': set(re.findall(r'<< "([a-z_]+) = "', port))}
        self.assertIn('widescreen', written['port'])
        self.assertIn('skip_logos', written['port'])
        ids = [s['id'] for s in m['settings']]
        self.assertEqual(len(ids), len(set(ids)))
        for setting in m['settings']:
            where = setting.get('in', 'main')
            keys = set(setting['defaults'])
            for choice in setting['choices']:
                self.assertEqual(set(choice['set']), keys, setting['id'])
            for key in keys:
                if where == 'main':
                    section, name = key.split('/')
                    self.assertEqual(section, 'video')
                else:
                    name = key
                    self.assertNotIn('/', key)
                self.assertIn(name, written[where], setting['id'])
            values = [c['set'][k] for c in setting['choices'] for k in keys]
            self.assertEqual(len(values), len(set(values)), setting['id'])
            self.assertIn(setting['defaults'], [c['set'] for c in setting['choices']], setting['id'])

    def test_release_zip_carries_the_manifest_at_its_top(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'no_manifest.zip'
            with zipfile.ZipFile(path, 'w') as archive:
                for name in REQUIRED:
                    if name != 'recomplauncher.json':
                        archive.writestr('TLOTR_TTA_Recomp_Bozo/' + name, b'fixture')
            self.assertIn('TLOTR_TTA_Recomp_Bozo/recomplauncher.json is missing', make_release.verify_zip(path))


if __name__ == '__main__': unittest.main()
