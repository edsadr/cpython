"""The mock Console on its own, until interrupted; from tests/:

    python -m mock_console [PORT]

It prints its address, for NSOLID_GRPC (with NSOLID_GRPC_INSECURE=1), then
every minute how many agents connected and what they sent. CI points the
agent at it to measure the agent's cost (pyperformance, agent on).
"""

import signal
import sys
import threading

from mock_console import MockConsole


def main() -> None:
    console = MockConsole(port=int(sys.argv[1]) if len(sys.argv) > 1 else 0)
    print(console.address, flush=True)
    done = threading.Event()
    for sig in (signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, lambda *_: done.set())
    while not done.wait(60):
        print(f"{len(console.sessions)} sessions, {len(console.events)} events", flush=True)
        console.events.clear()  # a long run would hold every metric otherwise
    print(f"{len(console.sessions)} sessions in all", flush=True)
    console.stop()


if __name__ == "__main__":
    main()
