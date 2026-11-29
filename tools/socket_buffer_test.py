"""Local loopback check for the UDP receive-buffer change.

This is a real OS socket test, not a Wi-Fi emulator. A receiver stops reading
for 100 ms while a sender pushes the requested bitrate in 1200-byte datagrams,
then drains. It compares the old fixed 100 KB SO_RCVBUF with the adaptive
window at 30, 75 and 100 Mbps. Loopback has no radio, so this only proves the
kernel-buffer part of the change.
"""

import socket
import time

FRAME_BYTES = 1200
BURST_SECONDS = 0.1


def adaptive_window(bitrate_kbps):
    return min(4 * 1024 * 1024, max(512 * 1024, bitrate_kbps * 20))


def run(buffer_bytes, datagrams):
    recv = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    recv.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, buffer_bytes)
    actual = recv.getsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF)
    recv.bind(("127.0.0.1", 0))
    recv.settimeout(0.25)
    port = recv.getsockname()[1]

    send = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    send.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 8 * 1024 * 1024)
    payload = b"x" * FRAME_BYTES

    time.sleep(0.05)
    sent = 0
    for _ in range(datagrams):
        try:
            send.sendto(payload, ("127.0.0.1", port))
            sent += 1
        except OSError:
            pass
    time.sleep(0.1)
    received = 0
    while True:
        try:
            recv.recvfrom(2048)
            received += 1
        except socket.timeout:
            break
    recv.close()
    send.close()
    return actual, sent, received


def main():
    print("loopback OS socket test; not a Wi-Fi measurement")
    for mbps in (30, 75, 100):
        datagrams = int(mbps * 1_000_000 / 8 * BURST_SECONDS / FRAME_BYTES)
        print(f"\n{mbps} Mbps for {BURST_SECONDS*1000:.0f} ms = {datagrams} datagrams")
        for label, size in (("old 100 KB", 100 * 1024),
                            (f"adaptive {adaptive_window(mbps*1000)//1024} KB",
                             adaptive_window(mbps * 1000))):
            actual, sent, received = run(size, datagrams)
            lost = sent - received
            print(f"  {label:18s} requested={size:>8,d} actual={actual:>8,d} "
                  f"sent={sent:>4d} received={received:>4d} lost={lost:>4d} "
                  f"({lost/sent*100:.1f}%)")


if __name__ == "__main__":
    main()
