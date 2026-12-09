"""Bounded summary of local MBoot logs; no firmware data is opened."""
from collections import Counter, deque
from pathlib import Path


def main():
    root = Path(__file__).resolve().parents[1] / 'logs'
    for kind in ('uart', 'stderr', 'trace'):
        path = root / f'mboot-{kind}.log'
        print(f'=== {kind.upper()} ===')
        if not path.exists():
            print('missing')
            continue
        size = path.stat().st_size
        print(f'{size} bytes')
        if size >= 16 * 1024 * 1024:
            print('WARNING: log reached 16 MiB cap; tail may be truncated')
        head, tail, events = [], deque(maxlen=12), Counter()
        with path.open(errors='replace') as f:
            for line in f:
                line = line.rstrip()[:500]
                if len(head) < 20:
                    head.append(line)
                tail.append(line)
                if any(x in line.lower() for x in ('invalid', 'exception', 'fail', 'ch-fcie:', 'unimplemented')):
                    events[line] += 1
        print('\n'.join(head))
        print('--- events ---')
        for line, count in events.most_common(12):
            print(f'{count}x {line}')
        print('--- tail ---')
        print('\n'.join(tail))


if __name__ == '__main__':
    main()
