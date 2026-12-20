#!/usr/bin/env python3

import argparse
import gzip

HEADER = (
    "HTTP/1.0 200 OK\r\n"
    "Content-Type: text/html; charset=utf-8\r\n"
    "Content-Encoding: gzip\r\n"
    "Content-Length: {length}\r\n"
    "Cache-Control: no-store\r\n"
    "\r\n"
)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("input", help="input HTML file")
    parser.add_argument("output", help="output response file")
    args = parser.parse_args()

    with open(args.input, "rb") as source:
        page = source.read()
    compressed = gzip.compress(page, compresslevel=9, mtime=0)
    if gzip.decompress(compressed) != page:
        raise ValueError("gzip round trip failed")
    response = HEADER.format(length=len(compressed)).encode() + compressed
    with open(args.output, "wb") as target:
        target.write(response)
    print(f"web page shrunk from {len(page)} to {len(compressed)} bytes")


if __name__ == "__main__":
    main()
