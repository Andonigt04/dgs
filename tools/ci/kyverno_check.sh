#!/usr/bin/env bash
# Runs the cluster's admission policies (k8s/policies/pod-security.yaml) OFFLINE against every workload
# manifest in k8s/. Kyverno auto-generates the Deployment/StatefulSet variants of the Pod rules, so this
# checks exactly what admission would. Exit status is non-zero if any resource fails any rule.
set -euo pipefail
kyverno="${KYVERNO:-kyverno}"
command -v "$kyverno" >/dev/null || kyverno="$HOME/.local/bin/kyverno"
# ⚠️ "fail: 0" ALONE PROVES NOTHING: a policy that matches nothing reports every resource as `skip`
# and zero failures (measured — the first version of this policy skipped all six manifests), and a
# resource OUTSIDE the policy's namespace is not even counted (measured with k8s/monitoring: 9 files,
# "pass: 7"). So each namespace is checked on its own, and every workload in it must have PASSED.
#
# `dgs-monitoring` (Prometheus, Grafana) is held to the SAME rules: the policy is applied with its
# namespace selector pointed there. Being ops tooling is no reason to run as root.
check_ns() {   # $1 = namespace, $2.. = manifest dirs/files
  local ns="$1"; shift
  local res=() n=0 f
  mapfile -t res < <(grep -lE '^kind: (Deployment|StatefulSet|DaemonSet|Job|Pod)$' $(find "$@" -name '*.yaml' ! -path 'k8s/policies/*'))
  local args=()
  for f in "${res[@]}"; do
    args+=(--resource "$f")
    n=$(( n + $(python3 -I -c 'import sys,yaml; print(sum(1 for d in yaml.safe_load_all(open(sys.argv[1])) if d and d.get("kind") in ("Deployment","StatefulSet","DaemonSet","Job","Pod") and d.get("metadata",{}).get("namespace")==sys.argv[2]))' "$f" "$ns") ))
  done
  local pol
  pol="$(mktemp --suffix=.yaml)"
  sed "s/kubernetes.io\/metadata.name: dgs\$/kubernetes.io\/metadata.name: $ns/" k8s/policies/pod-security.yaml > "$pol"
  local out
  out="$("$kyverno" apply "$pol" "${args[@]}" 2>&1)" || true
  rm -f "$pol"
  echo "$out"
  echo "$out" | grep -qE "pass: $n, fail: 0, warn: 0, error: 0, skip: 0" \
    || { echo "kyverno [$ns]: expected pass: $n with no fail/skip (some manifest violates or was not evaluated)"; exit 1; }
  echo "kyverno [$ns]: all $n workloads evaluated and admitted"
}
mapfile -t dgsdirs < <(find k8s -mindepth 1 -maxdepth 1 -type d ! -name policies ! -name monitoring)
check_ns dgs "${dgsdirs[@]}"
check_ns dgs-monitoring k8s/monitoring
