#!/usr/bin/env python3
"""
Kitsas MCP -palvelimen savutesti.

Käyttö:
    python mcp_savutesti.py --token <TOKEN> [--portti 7387] [--kutsu tilit '{"haku":"3"}']

Testaa: tunnistautumisen hylkäyksen, initialize, tools/list ja jokaisen
lukutyökalun oletusparametreilla (tai annetun yksittäisen kutsun).
Ei koskaan kutsu kirjoittavia työkaluja ilman kuivaharjoitusta.
"""
import argparse
import json
import sys
import urllib.request
import urllib.error


def post(url, token, viesti):
    data = json.dumps(viesti).encode("utf-8")
    req = urllib.request.Request(url, data=data, method="POST")
    req.add_header("Content-Type", "application/json")
    req.add_header("Accept", "application/json, text/event-stream")
    if token is not None:
        req.add_header("Authorization", f"Bearer {token}")
    try:
        with urllib.request.urlopen(req, timeout=150) as vastaus:
            runko = vastaus.read().decode("utf-8")
            return vastaus.status, (json.loads(runko) if runko else None)
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode("utf-8", "replace")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--token", required=True)
    p.add_argument("--portti", type=int, default=7387)
    p.add_argument("--kutsu", nargs=2, metavar=("TYOKALU", "JSON"))
    a = p.parse_args()
    url = f"http://127.0.0.1:{a.portti}/mcp"

    status, _ = post(url, "vaara-token", {"jsonrpc": "2.0", "id": 0, "method": "ping"})
    print(f"[{'OK' if status == 401 else 'VIRHE'}] väärä token -> HTTP {status}")

    status, init = post(url, a.token, {
        "jsonrpc": "2.0", "id": 1, "method": "initialize",
        "params": {"protocolVersion": "2025-06-18", "capabilities": {},
                   "clientInfo": {"name": "savutesti", "version": "1"}}})
    print(f"[{'OK' if status == 200 else 'VIRHE'}] initialize -> {status} {init and init.get('result', {}).get('serverInfo')}")
    status, _ = post(url, a.token, {"jsonrpc": "2.0", "method": "notifications/initialized"})
    print(f"[{'OK' if status == 202 else 'VIRHE'}] notifications/initialized -> HTTP {status}")

    status, lista = post(url, a.token, {"jsonrpc": "2.0", "id": 2, "method": "tools/list"})
    tyokalut = [t["name"] for t in lista["result"]["tools"]]
    print(f"[OK] tools/list -> {', '.join(tyokalut)}")

    kutsut = [(a.kutsu[0], json.loads(a.kutsu[1]))] if a.kutsu else [
        (n, {}) for n in tyokalut if n not in ("budjetti_kirjoita", "tosite", "tilin_viennit", "budjetti_pohja")]
    virheita = 0
    for i, (nimi, parametrit) in enumerate(kutsut, start=10):
        status, tulos = post(url, a.token, {"jsonrpc": "2.0", "id": i, "method": "tools/call",
                                            "params": {"name": nimi, "arguments": parametrit}})
        r = tulos.get("result", {}) if isinstance(tulos, dict) else {}
        teksti = r.get("content", [{}])[0].get("text", str(tulos))
        virhe = status != 200 or r.get("isError")
        virheita += bool(virhe)
        print(f"[{'VIRHE' if virhe else 'OK'}] {nimi} -> {teksti[:300]}{'…' if len(teksti) > 300 else ''}")
    return 1 if virheita else 0


if __name__ == "__main__":
    sys.exit(main())
