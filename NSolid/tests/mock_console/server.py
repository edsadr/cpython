from __future__ import annotations

import importlib
import os
import queue
import subprocess
import sys
import tempfile
import threading
import time
import uuid
from collections.abc import Callable
from concurrent import futures
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import grpc

PROTO_DIR = Path(__file__).resolve().parents[2] / "proto"
_GENERATED: Path | None = None

_MESSAGE_PROTOS = [
    "asset.proto", "blocked_loop.proto", "command.proto", "common.proto", "exit.proto",
    "info.proto", "metrics.proto", "packages.proto", "profile.proto", "reconfigure.proto",
    "source_code.proto", "startup_times.proto", "nsolid_service.proto",
    "opentelemetry/proto/common/v1/common.proto",
    "opentelemetry/proto/resource/v1/resource.proto",
    "opentelemetry/proto/metrics/v1/metrics.proto",
    "opentelemetry/proto/trace/v1/trace.proto",
    "opentelemetry/proto/logs/v1/logs.proto",
    "opentelemetry/proto/profiles/v1development/profiles.proto",
    "opentelemetry/proto/collector/metrics/v1/metrics_service.proto",
    "opentelemetry/proto/collector/trace/v1/trace_service.proto",
    "opentelemetry/proto/collector/logs/v1/logs_service.proto",
    "opentelemetry/proto/collector/profiles/v1development/profiles_service.proto",
]


class _Protos:
    """The generated message modules, by short name."""

    def __init__(self, root: Path):
        sys.path.insert(0, str(root))
        imp = importlib.import_module
        self.asset = imp("asset_pb2")
        self.blocked_loop = imp("blocked_loop_pb2")
        self.command = imp("command_pb2")
        self.common = imp("common_pb2")
        self.exit = imp("exit_pb2")
        self.info = imp("info_pb2")
        self.metrics = imp("metrics_pb2")
        self.packages = imp("packages_pb2")
        self.profile = imp("profile_pb2")
        self.reconfigure = imp("reconfigure_pb2")
        self.source_code = imp("source_code_pb2")
        self.startup_times = imp("startup_times_pb2")
        self.service = imp("nsolid_service_pb2")
        self.otlp_metrics = imp("opentelemetry.proto.collector.metrics.v1.metrics_service_pb2")
        self.otlp_trace = imp("opentelemetry.proto.collector.trace.v1.trace_service_pb2")
        self.otlp_logs = imp("opentelemetry.proto.collector.logs.v1.logs_service_pb2")
        self.otlp_profiles = imp(
            "opentelemetry.proto.collector.profiles.v1development.profiles_service_pb2")


_protos: _Protos | None = None


def load_protos() -> _Protos:
    """Generates Python code for proto/ once per test run, with grpcio-tools."""
    global _protos, _GENERATED
    if _protos is not None:
        return _protos
    out = Path(tempfile.mkdtemp(prefix="nsolid-protos-"))
    subprocess.run(
        [sys.executable, "-m", "grpc_tools.protoc", f"-I{PROTO_DIR}", f"--python_out={out}",
         *[str(PROTO_DIR / p) for p in _MESSAGE_PROTOS]],
        check=True,
    )
    for d, _, files in os.walk(out):
        if any(f.endswith("_pb2.py") for f in files):
            Path(d, "__init__.py").touch(exist_ok=True)
    Path(out, "__init__.py").unlink(missing_ok=True)
    _GENERATED = out
    _protos = _Protos(out)
    return _protos


@dataclass
class Event:
    method: str
    agent_id: str
    metadata: dict[str, str]
    message: Any
    at: float = field(default_factory=time.monotonic)
    peer: str = ""  # the client certificate's common name, over mutual TLS


@dataclass
class ServerTls:
    """PEM files for a Console that asks every agent for a client certificate."""

    key: Path
    cert: Path
    ca: Path  # the CA that signs the agents' certificates


def _peer(context: grpc.ServicerContext) -> str:
    names = context.auth_context().get("x509_common_name") or [b""]
    return names[0].decode()


class Session:
    """One Command stream."""

    def __init__(self, agent_id: str, metadata: dict[str, str], peer: str = ""):
        self.agent_id = agent_id
        self.metadata = metadata
        self.peer = peer
        self.outgoing: queue.Queue = queue.Queue()
        self.acks = 0
        self.closed = threading.Event()
        self.opened_at = time.monotonic()

    def end(self, code: grpc.StatusCode | None = None) -> None:
        self.outgoing.put(("end", code))


class MockConsole:
    # Every wait takes this many times longer: the harness raises it for
    # builds that run Python slower (conftest.SLOW).
    slow: float = 1

    def __init__(self, *, refuse: grpc.StatusCode | None = None, tls: ServerTls | None = None,
                 port: int = 0):
        self.p = load_protos()
        self.refuse = refuse
        self.tls = tls
        self.events: list[Event] = []
        self.sessions: list[Session] = []
        self._cv = threading.Condition()
        self._server = grpc.server(
            futures.ThreadPoolExecutor(max_workers=32),
            options=[("grpc.max_receive_message_length", 64 * 1024 * 1024)],
        )
        self._server.add_generic_rpc_handlers(self._handlers())
        if tls is None:
            self.port = self._server.add_insecure_port(f"127.0.0.1:{port}")
        else:
            creds = grpc.ssl_server_credentials(
                [(tls.key.read_bytes(), tls.cert.read_bytes())],
                root_certificates=tls.ca.read_bytes(), require_client_auth=True)
            self.port = self._server.add_secure_port(f"127.0.0.1:{port}", creds)
        self._server.start()

    @property
    def address(self) -> str:
        return f"127.0.0.1:{self.port}"

    def env(self, **extra: str) -> dict[str, str]:
        """The environment of a process that should connect here."""
        env = dict(os.environ)
        for k in list(env):
            if k.startswith("NSOLID_"):
                del env[k]
        env["NSOLID_GRPC"] = self.address
        # Tests read what Python prints: no colors, even where FORCE_COLOR is
        # set, as in CI (Python 3.13 and later color tracebacks).
        env["PYTHON_COLORS"] = "0"
        if self.tls is None:
            env["NSOLID_GRPC_INSECURE"] = "1"
        env.update(extra)
        return env

    def stop(self) -> None:
        for s in self.sessions:
            s.end()
        self._server.stop(grace=0.5).wait()

    # -- what tests call ---------------------------------------------------------

    def wait_session(self, timeout: float = 10, after: int = 0) -> Session:
        with self._cv:
            ok = self._cv.wait_for(lambda: len(self.sessions) > after, timeout * self.slow)
            if not ok:
                raise TimeoutError("no Command stream opened")
            return self.sessions[after]

    def command(self, session: Session, command: str, **args: Any) -> str:
        """Writes a CommandRequest to the agent; returns its requestId."""
        p = self.p
        req = p.command.CommandRequest(
            requestId=str(uuid.uuid4()), id=session.agent_id, command=command)
        if "reconfigure" in args:
            req.args.reconfigure.CopyFrom(p.reconfigure.ReconfigureBody(**args["reconfigure"]))
        if "profile" in args:
            req.args.profile.CopyFrom(p.profile.ProfileArgs(**args["profile"]))
        if "source_code" in args:
            req.args.source_code.CopyFrom(p.source_code.SourceCodeArgs(**args["source_code"]))
        session.outgoing.put(("command", req))
        return req.requestId

    def wait_event(
        self,
        method: str,
        predicate: Callable[[Event], bool] | None = None,
        timeout: float = 10,
    ) -> Event:
        def find() -> Event | None:
            for e in self.events:
                if e.method == method and (predicate is None or predicate(e)):
                    return e
            return None

        with self._cv:
            found = None

            def ready() -> bool:
                nonlocal found
                found = find()
                return found is not None

            if not self._cv.wait_for(ready, timeout * self.slow):
                seen = sorted({e.method for e in self.events})
                raise TimeoutError(f"no {method} event; saw {seen}")
            return found  # type: ignore[return-value]

    def reply(self, session: Session, command: str, method: str, timeout: float = 10,
              **args: Any) -> Event:
        """Sends a command and waits for the export that answers it."""
        rid = self.command(session, command, **args)
        return self.wait_event(method, lambda e: e.message.common.requestId == rid, timeout)

    def count(self, method: str) -> int:
        with self._cv:
            return sum(1 for e in self.events if e.method == method)

    # -- the services ------------------------------------------------------------

    def _record(self, method: str, context: grpc.ServicerContext, message: Any) -> None:
        md = {k: v for k, v in context.invocation_metadata()}
        with self._cv:
            self.events.append(
                Event(method, md.get("nsolid-agent-id", ""), md, message, peer=_peer(context)))
            self._cv.notify_all()

    def _check(self, context: grpc.ServicerContext) -> bool:
        if self.refuse is not None:
            context.abort(self.refuse, "refused by the mock Console")
        return True

    def _handlers(self):
        p = self.p
        Empty = p.service.EventResponse

        def unary(name, req_type, resp_type=Empty):
            def handle(request, context):
                self._check(context)
                self._record(name, context, request)
                return resp_type()

            return grpc.unary_unary_rpc_method_handler(
                handle, request_deserializer=req_type.FromString,
                response_serializer=resp_type.SerializeToString)

        def assets(name):
            def handle(request_iterator, context):
                self._check(context)
                chunks = list(request_iterator)
                self._record(name, context, chunks)
                return Empty()

            return grpc.stream_unary_rpc_method_handler(
                handle, request_deserializer=p.asset.Asset.FromString,
                response_serializer=Empty.SerializeToString)

        def command(request_iterator, context):
            self._check(context)
            md = {k: v for k, v in context.invocation_metadata()}
            session = Session(md.get("nsolid-agent-id", ""), md, _peer(context))
            with self._cv:
                self.sessions.append(session)
                self._cv.notify_all()

            def read_acks():
                try:
                    for _ in request_iterator:
                        session.acks += 1
                except grpc.RpcError:
                    pass
                session.outgoing.put(("closed", None))

            threading.Thread(target=read_acks, daemon=True).start()
            try:
                while context.is_active():
                    try:
                        kind, item = session.outgoing.get(timeout=0.2)
                    except queue.Empty:
                        continue
                    if kind == "command":
                        yield item
                    elif kind == "end":
                        if item is not None:
                            context.abort(item, "ended by the mock Console")
                        return
                    elif kind == "closed":
                        return
            finally:
                session.closed.set()

        nsolid = grpc.method_handlers_generic_handler("grpcagent.NSolidService", {
            "Command": grpc.stream_stream_rpc_method_handler(
                command, request_deserializer=p.command.CommandResponse.FromString,
                response_serializer=p.command.CommandRequest.SerializeToString),
            "ExportAsset": assets("ExportAsset"),
            "ExportContinuousProfile": assets("ExportContinuousProfile"),
            "ExportExit": unary("ExportExit", p.exit.ExitEvent),
            "ExportInfo": unary("ExportInfo", p.info.InfoEvent),
            "ExportMetrics": unary("ExportMetrics", p.metrics.MetricsEvent),
            "ExportPackages": unary("ExportPackages", p.packages.PackagesEvent),
            "ExportBlockedLoop": unary("ExportBlockedLoop", p.blocked_loop.BlockedLoopEvent),
            "ExportUnblockedLoop": unary("ExportUnblockedLoop", p.blocked_loop.UnblockedLoopEvent),
            "ExportReconfigure": unary("ExportReconfigure", p.reconfigure.ReconfigureEvent),
            "ExportSourceCode": unary("ExportSourceCode", p.source_code.SourceCodeEvent),
            "ExportStartupTimes": unary("ExportStartupTimes", p.startup_times.StartupTimesEvent),
        })
        om, ot, ol, op = p.otlp_metrics, p.otlp_trace, p.otlp_logs, p.otlp_profiles
        otlp = [
            grpc.method_handlers_generic_handler(
                "opentelemetry.proto.collector.metrics.v1.MetricsService",
                {"Export": unary("OtlpMetrics", om.ExportMetricsServiceRequest,
                                 om.ExportMetricsServiceResponse)}),
            grpc.method_handlers_generic_handler(
                "opentelemetry.proto.collector.trace.v1.TraceService",
                {"Export": unary("OtlpTraces", ot.ExportTraceServiceRequest,
                                 ot.ExportTraceServiceResponse)}),
            grpc.method_handlers_generic_handler(
                "opentelemetry.proto.collector.logs.v1.LogsService",
                {"Export": unary("OtlpLogs", ol.ExportLogsServiceRequest,
                                 ol.ExportLogsServiceResponse)}),
            grpc.method_handlers_generic_handler(
                "opentelemetry.proto.collector.profiles.v1development.ProfilesService",
                {"Export": unary("OtlpProfiles", op.ExportProfilesServiceRequest,
                                 op.ExportProfilesServiceResponse)}),
        ]
        return (nsolid, *otlp)
