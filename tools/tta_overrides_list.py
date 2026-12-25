"""tta_overrides_list.py <runtime dir> <region table> <out.txt>: every guest address the port overrides.

Scans runtime/*.cpp for registerFunction(addr::<name>, ...) and writes one "override 0xADDR" line per address, from the
release's table (recomp/regions, tools/tta_addresses.py): the --overrides list bozo-externals reads (BozoEngine
tools/externals). An address the port registers must be an override in the generated code, or a direct call would skip
the port's function: so a registerFunction this cannot resolve to a function of the table is an error.
"""
import pathlib
import re
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import tta_addresses  # noqa: E402


def overrides(runtime, table):
    addresses = set()
    for source in sorted(pathlib.Path(runtime).glob("*.cpp")):
        text = tta_addresses.code(source.read_text(encoding="utf-8"))
        for call in re.finditer(r"\bregisterFunction\s*\(\s*([^,()]*)", text):
            where = f"{source.name}:{text.count(chr(10), 0, call.start()) + 1}"
            name = re.fullmatch(r"(?:tta::)?addr::(\w+)", call.group(1).strip())
            if not name:
                raise tta_addresses.TableError(f"{where}: registerFunction({call.group(1).strip()}, ..): not an addr:: name")
            try:
                addresses.add(table.address(name.group(1), "function"))
            except tta_addresses.TableError as error:
                raise tta_addresses.TableError(f"{where}: {error}") from None
    if not addresses:
        raise tta_addresses.TableError(f"no registerFunction in {runtime}")
    return addresses


def main() -> int:
    if len(sys.argv) != 4:
        print(__doc__, file=sys.stderr)
        return 2
    try:
        addresses = overrides(sys.argv[1], tta_addresses.load(sys.argv[2]))
    except tta_addresses.TableError as error:
        print(f"tta_overrides_list: {error}", file=sys.stderr)
        return 1
    pathlib.Path(sys.argv[3]).write_text("".join(f"override 0x{a:x}\n" for a in sorted(addresses)), encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
