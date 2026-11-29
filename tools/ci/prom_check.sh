#!/usr/bin/env bash
# promtool over the Prometheus config and alerts EMBEDDED in k8s/monitoring/prometheus.yaml (the same
# bytes the cluster mounts), plus the alert unit tests in k8s/monitoring/alerts_test.yml.
# Image pinned by digest (see falco_check.sh for why).
set -euo pipefail
image="quay.io/prometheus/prometheus@sha256:8672a850efe2f9874702406c8318704edb363587f8c2ca88586b4c8fdb5cea24"   # v3.5.0
engine="${CONTAINER_ENGINE:-$(command -v docker || command -v podman)}"
work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT
python3 -I - "$work" <<'PY'
import sys, yaml
out = sys.argv[1]
cm = [d for d in yaml.safe_load_all(open("k8s/monitoring/prometheus.yaml")) if d and d.get("kind") == "ConfigMap"][0]
open(f"{out}/dgs-alerts.yml", "w").write(cm["data"]["dgs-alerts.yml"])
open(f"{out}/prometheus.yml", "w").write(cm["data"]["prometheus.yml"].replace("/etc/prometheus/rules/*.yml", "/p/dgs-alerts.yml"))
PY
cp k8s/monitoring/alerts_test.yml "$work/"
chmod -R a+rX "$work"
run() { "$engine" run --rm --entrypoint promtool -v "$work:/p:ro,z" -w /p "$image" "$@"; }
run check config /p/prometheus.yml
run test rules /p/alerts_test.yml
echo "promtool: config, rules and alert tests OK"
