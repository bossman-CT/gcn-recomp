"""What a netplay session sends, checked against the host's memory card.

A relay on 127.0.0.1 between the two instances of a test: the joiner joins the relay's port, and
the relay passes every packet on and keeps a copy. When both are done, it searches the copies for
anything out of the card. Nothing of a card may go between the players.

    python tools/netplay_capture.py <relay port> <host port> <card.raw> [text ...]

Runs until no packet came for 10 s (after the first one). Two searches, over what each side sent:

- Each `text`, as ASCII and as UTF-16 (a name that somebody typed, say).
- Each piece of 8 bytes of the card that is not plain filler (5 different bytes or more). A copy of
  any part of the card, at any place in a packet, has many of them.

It also searches for a piece that the relay itself puts into a copy, so a search that finds nothing
is known to work. Exit code 0 when nothing of the card was sent.
"""
import socket
import sys
import time

LOCAL = "127.0.0.1"


def relay(relay_port, host_port):
    """The packets each side sent: (from the joiner, from the host)."""
    front = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)  # the joiner's side
    front.bind((LOCAL, relay_port))
    back = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)   # the host's side
    back.bind((LOCAL, 0))
    import select
    sent = ([], [])
    joiner = None
    last = None
    while last is None or time.monotonic() - last < 10:
        for s in select.select([front, back], [], [], 1)[0]:
            try:
                data, addr = s.recvfrom(65535)
            except ConnectionResetError:  # Windows: the other side's socket is not there (yet)
                continue
            last = time.monotonic()
            if s is front:
                joiner = addr
                sent[0].append(data)
                back.sendto(data, (LOCAL, host_port))
            elif joiner:
                sent[1].append(data)
                front.sendto(data, joiner)
    return sent


def main():
    relay_port, host_port = int(sys.argv[1]), int(sys.argv[2])
    with open(sys.argv[3], "rb") as f:
        card = f.read()
    texts = sys.argv[4:]
    pieces = {card[i:i + 8] for i in range(len(card) - 7)}
    pieces = {p for p in pieces if len(set(p)) >= 5}
    print(f"relay {relay_port} -> {host_port}; {len(pieces)} pieces of the card to look for", flush=True)

    def found(packets):
        hits = set()
        for data in packets:
            for i in range(len(data) - 7):
                if data[i:i + 8] in pieces:
                    hits.add(data[i:i + 8])
        named = [t for t in texts for data in packets
                 if t.encode() in data or t.encode("utf-16-le") in data or t.encode("utf-16-be") in data]
        return hits, sorted(set(named))

    bad = False
    for who, packets in zip(("joiner", "host"), relay(relay_port, host_port)):
        hits, named = found(packets)
        size = sum(len(p) for p in packets)
        print(f"the {who} sent {len(packets)} packets, {size} bytes, the largest {max(map(len, packets), default=0)}: "
              f"{len(hits)} pieces of the card, texts found: {named or 'none'}")
        bad |= bool(hits or named) or not packets
        planted = (packets or [b""])[0] + next(iter(pieces)) + "".join(texts).encode()
        control = found([planted])
        if not control[0] or len(control[1]) != len(set(texts)):
            print("the search does not find what was planted")
            bad = True
    print("RESULT: " + ("FAILED" if bad else "nothing of the card was sent"))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
