"""Build a sparse user-area image from an explicit byte-offset manifest."""
import argparse
import json
from pathlib import Path
import shutil


def build(manifest, output):
    manifest, output = Path(manifest), Path(output)
    spec = json.loads(manifest.read_text())
    size = spec['size_bytes']
    if type(size) is not int or size <= 0 or size % 512:
        raise ValueError('invalid image size')
    ranges = []
    for entry in spec['segments']:
        src = manifest.parent / entry['file']
        start = entry['offset_bytes']
        length = src.stat().st_size
        if (not src.is_file() or type(start) is not int or start < 0 or
                start % 512 or not length or length % 512 or start + length > size):
            raise ValueError(f'invalid segment: {src}')
        ranges.append((start, start + length, src))
    ranges.sort()
    if any(a[1] > b[0] for a, b in zip(ranges, ranges[1:])):
        raise ValueError('overlapping segments')
    with output.open('xb') as dst:
        try:
            dst.truncate(size)
            for start, end, src in ranges:
                dst.seek(start)
                with src.open('rb') as stream:
                    shutil.copyfileobj(stream, dst)
                if dst.tell() != end:
                    raise ValueError('source size changed')
        except BaseException:
            dst.close()
            output.unlink()
            raise


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('manifest')
    parser.add_argument('output')
    args = parser.parse_args()
    build(args.manifest, args.output)
