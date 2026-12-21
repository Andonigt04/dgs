#!/bin/bash
# Runs ON the server, as root. Creates what is missing with random values; never replaces or prints them.
set -euo pipefail
K="/usr/local/bin/kubectl -n dgs"
rnd() { head -c "$1" /dev/urandom | base64 -w0 | tr -d '/+='; }
has() { $K get secret "$1" >/dev/null 2>&1; }
put() { $K create secret generic "$@" >/dev/null && echo "secret $1 created"; }   # /dev/fd: nothing in `ps`

has dgs-cluster || put dgs-cluster --from-env-file=<(echo "DGS_CLUSTER_SECRET=$(rnd 32)")
has dgs-udp     || put dgs-udp     --from-env-file=<(echo "DGS_UDP_MASTER=$(rnd 32)"; echo "DGS_UDP_KEY=$(rnd 32)")
has survival-api-secret || put survival-api-secret --from-env-file=<(echo "DB_PASSWORD=$(rnd 24)")
if ! has survival-api-env; then
    # The API gets only the TICKET key derived from the cluster secret (dgs/ticket.h), never the secret.
    ticket=$($K get secret dgs-cluster -o jsonpath='{.data.DGS_CLUSTER_SECRET}' | python3 -c '
import sys,base64,hashlib,hmac
s = base64.b64decode(sys.stdin.read())
print(hmac.new(hashlib.sha256(s).digest(), b"dgs-player-ticket-v1", hashlib.sha256).hexdigest())')
    put survival-api-env --from-env-file=<(
        echo "JWT_SECRET=$(rnd 32)"; echo "ADMIN_PASSWORD=$(rnd 18)"; echo "PLAYER_TICKET_KEY=$ticket"; echo "PGSSLMODE=disable"
        echo "GAME_MONGO_URI=mongodb://mongodb:27017/?serverSelectionTimeoutMS=2000"; echo "GAME_MONGO_DB=dgs_persistance")
fi
if ! has survival-api-config; then
    put survival-api-config --from-file=config.json=<($K get secret survival-api-secret -o jsonpath='{.data.DB_PASSWORD}' | python3 -c '
import sys,base64,json
pw = base64.b64decode(sys.stdin.read()).decode()
print(json.dumps({"listeners":[{"address":"0.0.0.0","port":8080,"https":False}],
 "db_clients":[{"name":"default","rdbms":"postgresql","host":"postgres-svc","port":5432,"dbname":"survival","user":"survival","passwd":pw,"connection_number":5,"auto_batch":False}],
 "app":{"threads_num":2,"log_level":"INFO","reuse_port":False,"idle_connection_timeout":60,"enable_session":False}}))')
fi
/usr/local/bin/kubectl -n dgs-monitoring get secret grafana-admin >/dev/null 2>&1 ||
    /usr/local/bin/kubectl -n dgs-monitoring create secret generic grafana-admin --from-file=password=<(printf %s "$(rnd 24)") >/dev/null
