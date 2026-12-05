"""TLS to the Console: CA bundles, client certificates and their renewal, the
key log. Mirrors N|Solid's test/agents/test-grpc-client-cert*.mjs and
test-grpc-keylog.mjs."""

import os
import shutil
import time

import pytest
from mock_console import MockConsole, Pki, ServerTls

pytestmark = pytest.mark.skipif(shutil.which("openssl") is None, reason="needs openssl")


@pytest.fixture(scope="module")
def pki(tmp_path_factory):
    p = Pki(tmp_path_factory.mktemp("pki"))
    p.server = ServerTls(*p.issue("console", server=True), ca=p.ca)
    p.alice = p.issue("agent-alice")
    p.bob = p.issue("agent-bob")
    return p


@pytest.fixture
def tls_console(pki):
    c = MockConsole(tls=pki.server)
    yield c
    c.stop()


def client_env(pki, key, cert, **extra):
    return {"NSOLID_GRPC_CERTS": str(pki.ca), "NSOLID_GRPC_CLIENT_CERT": str(cert),
            "NSOLID_GRPC_CLIENT_KEY": str(key), **extra}


def test_connects_with_a_client_certificate(agent, tls_console, pki):
    a = agent(using=tls_console, **client_env(pki, *pki.alice))
    s = a.session()
    assert s.peer == "agent-alice"
    info = tls_console.reply(s, "info", "ExportInfo")
    assert info.peer == "agent-alice"


def test_without_a_client_certificate_the_console_refuses(agent, tls_console, pki):
    a = agent(using=tls_console, NSOLID_GRPC_CERTS=str(pki.ca))
    with pytest.raises(TimeoutError):
        a.session(timeout=3)


def test_a_half_configured_client_certificate_is_left_out(agent, tls_console, pki):
    key, _ = pki.alice
    a = agent(using=tls_console, NSOLID_GRPC_CERTS=str(pki.ca), NSOLID_GRPC_CLIENT_KEY=str(key))
    with pytest.raises(TimeoutError):
        a.session(timeout=3)
    a.proc.kill()
    _, err = a.proc.communicate()
    assert "NSOLID_GRPC_CLIENT_CERT and NSOLID_GRPC_CLIENT_KEY go together" in err


def test_the_console_name_is_checked(agent, pki, tmp_path):
    # A certificate from the right CA, for another host.
    elsewhere = ServerTls(*pki.issue("elsewhere", server=True, san="DNS:elsewhere.invalid"),
                          ca=pki.ca)
    c = MockConsole(tls=elsewhere)
    try:
        a = agent(using=c, **client_env(pki, *pki.alice))
        with pytest.raises(TimeoutError):
            a.session(timeout=3)
    finally:
        c.stop()


def test_a_renewed_client_certificate_is_used_from_the_next_connection(agent, pki, tmp_path):
    # The files the agent reads; the renewal replaces them in place.
    key, cert = tmp_path / "client.key", tmp_path / "client.pem"
    shutil.copy(pki.alice[0], key)
    shutil.copy(pki.alice[1], cert)
    first = MockConsole(tls=pki.server)
    port = first.port
    a = agent(using=first, NSOLID_TEST_CERT_REFRESH="1", **client_env(pki, key, cert))
    assert a.session().peer == "agent-alice"

    for src, dst in ((pki.bob[0], key), (pki.bob[1], cert)):
        tmp = dst.with_suffix(".new")
        shutil.copy(src, tmp)
        os.replace(tmp, dst)
    time.sleep(2.5)  # past the agent's next read of the files
    first.stop()

    second = MockConsole(tls=pki.server, port=port)
    try:
        assert second.wait_session(timeout=20).peer == "agent-bob"
    finally:
        second.stop()


def test_the_key_log(agent, tls_console, pki, tmp_path):
    a = agent(using=tls_console, cwd=str(tmp_path), NSOLID_GRPC_KEYLOG="1",
              **client_env(pki, *pki.alice))
    a.session()
    log = tmp_path / f"nsolid-tls-keylog-{a.pid}.log"
    deadline = time.monotonic() + 5
    while not (log.exists() and log.read_text()) and time.monotonic() < deadline:
        time.sleep(0.1)
    lines = log.read_text().splitlines()
    # NSS key log lines: a label, the client random, a secret.
    assert lines and all(len(line.split()) == 3 for line in lines)
    assert any(line.startswith("CLIENT_TRAFFIC_SECRET_0 ") for line in lines)


def test_no_key_log_unless_asked(agent, tls_console, pki, tmp_path):
    a = agent(using=tls_console, cwd=str(tmp_path), NSOLID_GRPC_KEYLOG="0",
              **client_env(pki, *pki.alice))
    a.session()
    assert not list(tmp_path.glob("nsolid-tls-keylog-*"))
