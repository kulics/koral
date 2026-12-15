#!/usr/bin/env python3
import argparse
import statistics
import subprocess
import time
import zlib

SIZE = 1024 * 1024
MASK32 = 0xFFFFFFFF


def random_bytes(count, state):
    out = bytearray()
    for _ in range(count):
        state = (state * 1664525 + 1013904223) & MASK32
        out.append(state >> 24)
    return bytes(out), state


def repeating(pattern, count):
    return (pattern * ((count + len(pattern) - 1) // len(pattern)))[:count]


def payloads():
    repetitive = b"0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ\n"
    text = (
        b"Koral streams compress reproducible text while preserving checksums "
        b"and bounded memory.\n"
    )
    random, _ = random_bytes(SIZE, 0x13579BDF)
    mixed = bytearray()
    state = 0x2468ACE0
    at = 0
    while at < SIZE:
        amount = min(4096, SIZE - at)
        shape = (at // 4096) % 4
        if shape == 0:
            mixed.extend(repeating(repetitive, amount))
        elif shape == 1:
            mixed.extend(repeating(text, amount))
        elif shape == 2:
            piece, state = random_bytes(amount, state)
            mixed.extend(piece)
        else:
            mixed.extend(((i * 37 + (at % 4096)) & 255) for i in range(amount))
        at += amount
    return {
        "repetitive": repeating(repetitive, SIZE),
        "text": repeating(text, SIZE),
        "random": random,
        "mixed": bytes(mixed),
    }


def checksum(data):
    value = 2166136261
    for byte in data:
        value ^= byte
        value = (value * 16777619) & MASK32
    return value


def time_zlib(data, runs):
    encode = []
    decode = []
    compressed = zlib.compress(data, 6)
    assert zlib.decompress(compressed) == data
    for _ in range(runs):
        started = time.process_time_ns()
        trial = zlib.compress(data, 6)
        encode.append(time.process_time_ns() - started)
        started = time.process_time_ns()
        decoded = zlib.decompress(trial)
        decode.append(time.process_time_ns() - started)
        assert decoded == data
    return int(statistics.median(encode)), int(statistics.median(decode)), len(compressed)


def parse_koral(output):
    result = {}
    for line in output.decode().splitlines():
        if not line.startswith("RESULT "):
            continue
        _, name, encode_ns, decode_ns, size, source_hash = line.split()
        result[name] = (int(encode_ns), int(decode_ns), int(size), int(source_hash))
    return result


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("binary")
    parser.add_argument("--runs", type=int, default=3)
    args = parser.parse_args()
    inputs = payloads()
    expected_hashes = {name: checksum(data) for name, data in inputs.items()}

    zlib_results = {
        name: time_zlib(data, args.runs) for name, data in inputs.items()
    }
    koral_runs = [parse_koral(subprocess.check_output([args.binary]))
                  for _ in range(args.runs)]
    if any(set(run) != set(inputs) for run in koral_runs):
        raise SystemExit("Koral benchmark returned an incomplete result set")

    print(
        f"zlib {zlib.ZLIB_VERSION} (Python {zlib.__name__} oracle); "
        f"median of {args.runs}"
    )
    print("| payload | encode Koral/zlib | decode Koral/zlib | Koral bytes | zlib bytes |")
    print("|---|---:|---:|---:|---:|")
    for name, data in inputs.items():
        koral = [run[name] for run in koral_runs]
        koral_encode = int(statistics.median(row[0] for row in koral))
        koral_decode = int(statistics.median(row[1] for row in koral))
        _, _, koral_size, source_hash = koral[0]
        if source_hash != expected_hashes[name]:
            raise SystemExit(f"{name}: Koral payload/checksum mismatch")
        if any(row[2] != koral_size or row[3] != source_hash for row in koral):
            raise SystemExit(f"{name}: nondeterministic Koral output")
        zlib_encode, zlib_decode, zlib_size = zlib_results[name]
        print(
            f"| {name} | {koral_encode / 1e6:.2f} ms / {zlib_encode / 1e6:.2f} ms "
            f"= {koral_encode / zlib_encode:.2f}x"
            f" | {koral_decode / 1e6:.2f} ms / {zlib_decode / 1e6:.2f} ms "
            f"= {koral_decode / zlib_decode:.2f}x"
            f" | {koral_size} | {zlib_size} |"
        )


if __name__ == "__main__":
    main()
