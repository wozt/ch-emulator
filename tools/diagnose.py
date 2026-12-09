"""Bounded summary of local MBoot logs; no firmware data is opened."""
from collections import Counter, deque
from pathlib import Path


def main():
    root = Path(__file__).resolve().parents[1] / 'logs'
    try:
        limit = int((root / 'mboot-limit.txt').read_text())
    except (OSError, ValueError):
        limit = None
    for kind in ('uart', 'stderr', 'trace'):
        path = root / f'mboot-{kind}.log'
        print(f'=== {kind.upper()} ===')
        if not path.exists():
            print('missing')
            continue
        size = path.stat().st_size
        print(f'{size} bytes')
        if limit is not None and size >= limit * 1024 * 1024:
            print(f'WARNING: log reached {limit} MiB cap; tail may be truncated')
        head, tail, events = [], deque(maxlen=12), Counter()
        details = deque(maxlen=40)
        with path.open(errors='replace') as f:
            for line in f:
                line = line.rstrip()[:500]
                if len(head) < 20:
                    head.append(line)
                tail.append(line)
                if (kind == "trace" and "ch-fcie:" in line) or (kind == "uart" and any(x in line.lower() for x in ("err", "timeout", "retry", "die"))):
                    details.append(line)
                if any(x in line.lower() for x in ('invalid', 'exception', 'fail', 'ch-fcie:', 'unimplemented')):
                    events[line] += 1
        print('\n'.join(head))
        print('--- events ---')
        for line, count in events.most_common(12):
            print(f'{count}x {line}')
        print('--- recent FCIE / errors ---')
        print('\n'.join(details))
        print('--- tail ---')
        print('\n'.join(tail))


if __name__ == '__main__':
    main()
