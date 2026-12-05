"""A mock N|Solid Console for the agent's tests.

A gRPC server built from the same protos as the agent (NSolid/proto). It
holds each agent's Command stream, sends it commands, and records every
export: N|Solid's own and OTLP metrics, traces and logs. Modeled on the
behavior of N|Solid's test/common/nsolid-grpc-agent, written anew.
"""

from .pki import Pki
from .server import Event, MockConsole, ServerTls, Session, load_protos

__all__ = ["Event", "MockConsole", "Pki", "ServerTls", "Session", "load_protos"]
