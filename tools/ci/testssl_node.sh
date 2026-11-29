#!/usr/bin/env bash
# Scans the TLS of a REAL node with testssl.sh: protocols, cipher suites, known vulnerabilities.
#
# The node is started with throwaway certificates (tools/tls/make_certs.sh) and, because the listener
# demands a client certificate (mutual TLS), testssl presents the node's own one (`--mtls`). Fails on
# any finding of severity HIGH or CRITICAL.
#
# usage: tools/ci/testssl_node.sh <path/to/head_server_node> [port]
set -euo pipefail
node="${1:?usage: $0 <head_server_node> [port]}"
port="${2:-24424}"
testssl="${TESTSSL:-$(command -v testssl.sh || echo "$HOME/.local/bin/testssl.sh")}"
work="$(mktemp -d)"
trap 'kill "$pid" 2>/dev/null || true; rm -rf "$work"' EXIT

./tools/tls/make_certs.sh "$work/tls" >/dev/null
cat "$work/tls/node.crt" "$work/tls/node.key" > "$work/client.pem"

DGS_TLS_CERT="$work/tls/node.crt" DGS_TLS_KEY="$work/tls/node.key" DGS_TLS_CA="$work/tls/ca.crt" \
  "$node" > "$work/node.log" 2>&1 &
pid=$!
for _ in $(seq 50); do (exec 3<>"/dev/tcp/127.0.0.1/$port") 2>/dev/null && break; sleep 0.1; done

"$testssl" --quiet --color 0 --warnings off --mtls "$work/client.pem" \
  --protocols --std --server-defaults --vulnerable \
  --jsonfile "$work/out.json" "127.0.0.1:$port" > "$work/report.txt" 2>&1 || true

kill "$pid" 2>/dev/null || true
grep -E "SSLv|TLS 1|Forward Secrecy|NULL|Anonymous|Export|RC4|3DES|CBC" "$work/report.txt" | head -30 || true

if ! [ -s "$work/out.json" ]; then
  echo "testssl produced no results (could the scanner connect?)"; cat "$work/report.txt"; cat "$work/node.log"; exit 1
fi
# The protocol line must show 1.3 offered — otherwise the scan reached something other than a TLS node.
jq -e '.[] | select(.id=="TLS1_3") | .finding | test("offered")' "$work/out.json" >/dev/null \
  || { echo "TLS 1.3 not offered: the scan did not reach a working TLS listener"; cat "$work/report.txt"; exit 1; }

# Two findings are properties of a PRIVATE mutual-TLS PKI, not of the node, and are excluded BY NAME:
#   cert_chain_of_trust  "self signed CA in chain" — the trust anchor IS our own CA (DGS_TLS_CA); a
#                        public CA would let anyone who can buy a certificate for our names in.
#   cert_revocation      no CRL/OCSP — internal certificates are short-lived (90 days here, hours with
#                        cert-manager in k8s/tls/) and rotated, which is the standard substitute.
# Everything else HIGH/CRITICAL fails — including the certificate lifespan, which is why the test leaf
# certificates are 90 days and not 10 years.
bad="$(jq -r '.[] | select(.severity=="HIGH" or .severity=="CRITICAL")
              | select(.id != "cert_chain_of_trust" and .id != "cert_revocation")
              | "\(.severity)  \(.id)  \(.finding)"' "$work/out.json")"
if [ -n "$bad" ]; then echo "testssl findings:"; echo "$bad"; exit 1; fi
echo "testssl: no HIGH/CRITICAL findings; protocols offered:"
jq -r '.[] | select(.id|test("^(SSLv2|SSLv3|TLS1|TLS1_1|TLS1_2|TLS1_3)$")) | "  \(.id): \(.finding)"' "$work/out.json"
