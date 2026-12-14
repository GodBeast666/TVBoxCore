"""Reproduce the Character.getNumericValue table with the bundled OpenJDK, without javac."""
import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TABLE = ROOT / 'src/runtime/java_numeric_ranges.inc'


def java_values(runtime):
    java = runtime / 'jre/bin/java.exe'
    version = subprocess.run([java, '-version'], check=True, capture_output=True, text=True).stderr
    if 'openjdk version "17.0.2"' not in version:
        raise ValueError('Expected the pinned OpenJDK 17.0.2 (Unicode 13)')
    with tempfile.TemporaryDirectory() as tmp:
        fixture = Path(tmp) / 'input'
        fixture.mkdir()
        (fixture / 'Numeric.j').write_bytes((ROOT / 'tests/fixtures/Numeric.j').read_bytes())
        # A suffixless output selects directory mode (no writable ZIP filesystem required).
        classes = Path(tmp) / 'classes'
        subprocess.run([java, '-cp', runtime / 'd2j/*', 'com.googlecode.d2j.jasmin.Jasmin2JarCmd',
                        '-cv', '6', '-o', classes, fixture], check=True)
        raw = subprocess.check_output([java, '-cp', classes, 'Numeric'])
    pairs = iter(map(int, raw.split()))
    values = dict(zip(pairs, pairs, strict=True))
    if len(values) != 1893:
        raise ValueError('Unexpected Unicode numeric data')
    return values


def render(values):
    ranges = []
    remaining = values.copy()
    while remaining:
        start = end = next(iter(remaining))
        initial = remaining.pop(start)
        stride = remaining.get(start + 1, initial) - initial
        while remaining.get(end + 1) == initial + (end + 1 - start) * stride:
            end += 1
            remaining.pop(end)
        ranges.append((start, end, initial, stride))
    restored = {c: initial + (c - start) * stride for start, end, initial, stride in ranges
                for c in range(start, end + 1)}
    if restored != values:
        raise ValueError('Lossy numeric range compression')
    rows = [f'{{0x{start:x}, 0x{end:x}, {initial}, {stride}}},' for start, end, initial, stride in ranges]
    return ('''// Character.getNumericValue(int), OpenJDK 17.0.2 (Unicode 13).
// For U+0000..U+10FFFF omit -1 and group consecutive values with constant stride.
// Each entry is {first, last, initial value, stride}; -2 denotes non-integral values.
''' + ''.join('            ' + ' '.join(rows[i:i+3]) + '\n' for i in range(0, len(rows), 3)))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--runtime', type=Path, default=ROOT / 'analyzer-runtime/misatv/jvm/portable')
    parser.add_argument('--write', action='store_true', help='Regenerate the table rather than verify it')
    args = parser.parse_args()
    table = render(java_values(args.runtime))
    if args.write:
        TABLE.write_text(table, encoding='utf8', newline='\n')
    elif table != TABLE.read_text(encoding='utf8'):
        raise SystemExit('Numeric ranges differ from the reference')
    print('Verified U+0000..U+10FFFF against OpenJDK 17.0.2')
