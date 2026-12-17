"""Replay the largest bidirectional TCP/UDP tuple from each Ethernet PCAP."""
import argparse
from collections import defaultdict
from pathlib import Path
from statistics import median
from subprocess import PIPE, run

import dpkt


def largest_tuple(path):
    groups = defaultdict(list)
    with path.open("rb") as stream:
        reader = dpkt.pcap.Reader(stream)
        if reader.datalink() != dpkt.pcap.DLT_EN10MB:
            raise ValueError(f"{path} requires Ethernet frames")
        for timestamp, frame in reader:
            try:
                ip = dpkt.ethernet.Ethernet(frame).data
                if not isinstance(ip, (dpkt.ip.IP, dpkt.ip6.IP6)):
                    continue
                transport = ip.data
                if not isinstance(transport, (dpkt.tcp.TCP, dpkt.udp.UDP)):
                    continue
                src = ip.src, transport.sport
                dst = ip.dst, transport.dport
                key = type(transport), min(src, dst), max(src, dst)
                groups[key].append((round(timestamp * 1_000_000), len(frame),
                                    len(transport.data), src))
            except dpkt.UnpackError:
                continue
    if not groups:
        raise ValueError(f"No TCP or UDP in {path}")
    return max(groups.values(), key=len)


def replay(executable, path):
    data = largest_tuple(path)
    first = data[0][3]
    samples = "".join(f"{t} {length} {payload} {1 if src == first else 2}\n"
                      for t, length, payload, src in data)
    result = run([str(executable.resolve()), "--replay"], input=samples, check=True,
                 stdout=PIPE, text=True)
    print(path.name, result.stdout, sep="\n", end="")
    lines = result.stdout.splitlines()
    assert len(lines) == 2
    for seq, line in zip((data, data[:5000]), lines):
        fields = dict(item.split("=") for item in line.split())
        assert int(fields["kept"]) == len(seq)
        if len(seq) > 1:
            intervals = [max(0, b[0] - a[0]) for a, b in zip(seq, seq[1:])]
            assert float(fields["iat_median"]) == median(intervals)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("captures", type=Path, nargs="+")
    args = parser.parse_args()
    for path in args.captures:
        replay(args.executable, path)
