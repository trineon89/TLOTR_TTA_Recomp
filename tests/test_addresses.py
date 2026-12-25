import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import tta_addresses  # noqa: E402
import tta_overrides_list  # noqa: E402

RUNTIME = ROOT / 'runtime'
USA = ROOT / 'recomp' / 'regions' / 'slus_210.27.txt'


class AddressTests(unittest.TestCase):
    def table(self, text):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        path = Path(folder.name, 'region.txt')
        path.write_text(text, encoding='utf-8')
        return tta_addresses.load(path)

    def runtime(self, text):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        Path(folder.name, 'a.cpp').write_text(text, encoding='utf-8')
        return folder.name

    def test_every_table_loads(self):
        names = set(tta_addresses.load(USA).names)
        for path in USA.parent.glob('*.txt'):
            table = tta_addresses.load(path)
            self.assertEqual(path.name, table.region.lower() + '.txt')
            self.assertEqual(set(table.names), names, path.name)
            self.assertEqual([name for name, _ in table.vu0_images], ['A', 'B'])
            self.assertEqual(table.video, 'pal' if path.name.startswith('sles') else 'ntsc', path.name)

    def test_the_header_of_the_runtime_is_written(self):
        with tempfile.TemporaryDirectory() as out:
            subprocess.run([sys.executable, '-I', str(ROOT / 'tools' / 'tta_addresses.py'), str(USA), str(RUNTIME), out],
                           check=True)
            self.assertIn('uint32_t frame_counter = 0x3b5720u;', Path(out, 'tta_addresses.h').read_text())
            self.assertIn('auto llobj_render = &func_0x1bdbe8;', Path(out, 'tta_originals.h').read_text())

    def test_the_video_standard_is_written(self):
        for video, pal in (('ntsc', 'false'), ('pal', 'true')):
            header = tta_addresses.addresses_header(self.table(f'region X\nvideo {video}\n'))
            self.assertIn(f'inline constexpr bool pal = {pal};', header)
        with self.assertRaises(tta_addresses.TableError):
            tta_addresses.addresses_header(self.table('region X\n'))

    def test_every_hook_is_an_override(self):
        calls = set()
        for source in RUNTIME.glob('*.cpp'):
            calls.update(re.findall(r'registerFunction\(addr::(\w+)', source.read_text(encoding='utf-8')))
        for path in USA.parent.glob('*.txt'):
            table = tta_addresses.load(path)
            self.assertEqual(tta_overrides_list.overrides(RUNTIME, table),
                             {table.address(name, 'function') for name in calls}, path.name)
        self.assertIn(0x216118, tta_overrides_list.overrides(RUNTIME, tta_addresses.load(USA)))

    def test_a_hook_that_cannot_be_resolved_stops_the_list(self):
        table = self.table('region X\nfunction known 0x200000\ndata word 0x300000\n')
        good = 'registry.registerFunction(addr::known, f);\n'
        self.assertEqual(tta_overrides_list.overrides(self.runtime(good), table), {0x200000})
        for bad in ('registerFunction(0x200000, f);', 'registerFunction(addr::unknown, f);',
                    'registerFunction(kHook, f);', 'registerFunction(addr::word, f);'):
            with self.subTest(bad), self.assertRaises(tta_addresses.TableError):
                tta_overrides_list.overrides(self.runtime(good + bad), table)
        with self.assertRaises(tta_addresses.TableError):
            tta_overrides_list.overrides(self.runtime('// registerFunction(addr::known, f)'), table)

    def test_a_broken_table_is_refused(self):
        for bad in ('function a 0x1\nfunction a 0x2', 'function a 0x1\ndata b 0x1', 'function a', 'function a -',
                    'thing a 0x1', 'data a 0x1 0x2', 'video', 'video secam'):
            with self.subTest(bad), self.assertRaises(tta_addresses.TableError):
                self.table('region X\n' + bad + '\n')

    def test_no_address_of_the_table_is_written_out_in_the_runtime(self):
        addresses = {value: name for name, (_, value, _) in tta_addresses.load(USA).names.items()}
        for source in sorted(RUNTIME.glob('*.[ch]*')):
            code = tta_addresses.code(source.read_text(encoding='utf-8'))
            for number, line in enumerate(code.split('\n'), 1):
                for m in re.finditer(r'\b(?:func_)?0[xX]([0-9a-fA-F]+)[uU]?\b', line):
                    self.assertNotIn(int(m.group(1), 16), addresses, f'{source.name}:{number}: {m.group()}')
                self.assertNotRegex(line, r'\bfunc_0x', f'{source.name}:{number}')


if __name__ == '__main__':
    unittest.main()
