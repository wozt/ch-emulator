"""Summarize local UART logs without reproducing sensitive log content."""
import argparse
from pathlib import Path


def summarize(lines):
    markers = {
        'sboot': 'UART_115200',
        'armfw_failure': 'AUTH_ARMFW_FAIL',
        'optee_unavailable': 'Optee OS is not running',
        'uboot': 'U-Boot 2011.06',
        'secure_init_failure': 'do_Secure_Init failed',
        'customer_auth_failure': 'Auth CustomerKeyBank FAIL',
        'console': '<< MStar >>#',
        'linux': 'Linux version ',
    }
    counts = dict.fromkeys(markers, 0)
    for line in lines:
        for name, marker in markers.items():
            if marker in line:
                counts[name] += 1
    return counts


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    args = parser.parse_args()
    with args.log.open(encoding='utf-8', errors='replace') as stream:
        counts = summarize(stream)
    for name, count in counts.items():
        print(f'{name}: {count}')
    print('Zero means not observed, not proof of success.')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
