"""Generate throwaway mTLS test PKI and run the loopback fixture."""

from pathlib import Path
import subprocess
import sys
import tempfile


def main(openssl, fixture):
    with tempfile.TemporaryDirectory(prefix="mcp-mtls-") as directory:
        root = Path(directory)

        def run(*args):
            subprocess.run([openssl, *args], cwd=root, check=True,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

        for ca in ("trusted", "other"):
            run("req", "-new", "-x509", "-newkey", "rsa:2048", "-nodes",
                "-days", "3653", "-subj", f"/CN=MCP fixture {ca}",
                "-addext", "basicConstraints=critical,CA:TRUE",
                "-addext", "keyUsage=critical,keyCertSign,cRLSign",
                "-keyout", f"{ca}.key", "-out", f"{ca}.pem")

        for name, ca, days, san in (
            ("server", "trusted", 3653, "IP:127.0.0.1"),
            ("server-wrong-host", "trusted", 3653, "IP:127.0.0.2"),
            ("alice", "trusted", 3653, "URI:urn:mcp-test:alice"),
            ("rotated", "trusted", 3653, "URI:urn:mcp-test:alice"),
            ("bob", "trusted", 3653, "URI:urn:mcp-test:bob"),
            ("expired", "trusted", 0, "URI:urn:mcp-test:alice"),
            ("untrusted", "other", 3653, "URI:urn:mcp-test:alice"),
        ):
            run("req", "-new", "-newkey", "rsa:2048", "-nodes", "-subj",
                f"/CN={name}", "-keyout", f"{name}.key", "-out", f"{name}.csr")
            purpose = "serverAuth" if name.startswith("server") else "clientAuth"
            (root / "leaf.ext").write_text(
                f"basicConstraints=critical,CA:FALSE\n"
                f"extendedKeyUsage={purpose}\nsubjectAltName={san}\n",
                encoding="ascii",
            )
            run("x509", "-req", "-in", f"{name}.csr", "-CA", f"{ca}.pem",
                "-CAkey", f"{ca}.key", "-CAcreateserial", "-days", str(days),
                "-extfile", "leaf.ext", "-out", f"{name}.pem")

        subprocess.run([fixture, directory], check=True, timeout=20)


if __name__ == "__main__":
    main(*sys.argv[1:])
