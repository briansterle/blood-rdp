# /// script
# dependencies = ["pyspnego>=0.11", "cryptography"]
# ///
"""Logs in to an RDP server with pyspnego, a CredSSP written independently of this project.

It wraps NTLM in SPNEGO and signs the list of mechanisms, as Windows clients do.
Usage: credssp_client.py HOST PORT USER PASSWORD
Exits 0 if the server went on to the RDP handshake, 1 if it turned the login down.
"""
import socket
import sys

import spnego
from spnego._credssp import CredSSPProxy
from spnego.tls import default_tls_context

host, port, user, password = sys.argv[1], int(sys.argv[2]), sys.argv[3], sys.argv[4]
sock = socket.create_connection((host, port), timeout=3)
sock.sendall(bytes.fromhex("030000130ee000000000000100080003000000"))
confirm = sock.recv(4096)
assert confirm[11] == 2 and confirm[15] == 2, f"server did not choose NLA: {confirm.hex()}"

context = CredSSPProxy(username=user, password=password, hostname=host, service="TERMSRV",
                       protocol="credssp", usage="initiate",
                       options=spnego.NegotiateOptions.use_ntlm | spnego.NegotiateOptions.use_negotiate)
token = context.step()
nudged = False
try:
    while not context.complete:
        if token:
            sock.sendall(token)
        # After TLS 1.3 finishes, pyspnego waits for a session ticket, which servers need not send.
        finished = not nudged and context._tls_object.version() is not None
        if finished:
            nudged = True
            sock.settimeout(0.3)
        try:
            data = sock.recv(65536)
        except TimeoutError:
            if not finished:
                raise
            token = context.step(b"")
            continue
        finally:
            sock.settimeout(3)
        if not data:
            sys.exit("server closed the connection during the login")
        token = context.step(data)
    sock.sendall(token)
except spnego.exceptions.SpnegoError as error:
    print(f"turned down: {error}")
    sys.exit(1)
# The server now waits for the MCS connect. Silence, not a hangup, means it accepted the login.
sock.settimeout(0.5)
try:
    data = sock.recv(1)
except TimeoutError:
    print("logged in")
    sys.exit(0)
sys.exit("server hung up after the login" if not data else "server spoke out of turn")
