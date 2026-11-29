#!/usr/bin/env bash
# Validates k8s/security/falco-dgs-rules.yaml with the REAL Falco binary, loaded on top of Falco's
# default ruleset (its macros — spawned_process, open_write, outbound… — are what the DGS rules use, so
# validating the file alone would not catch a misspelt macro). Same bytes the cluster loads via
# `--set-file customRules` (k8s/security/falco-values.yaml).
#
# The image is pinned by DIGEST, not tag: a mutable tag is how the trivy-action hijack worked (2026).
set -euo pipefail
image="docker.io/falcosecurity/falco@sha256:a8aca039f2b19e9c4e2cbad36d1766a82489d847871fd00c6215d2260bdeda79"   # 0.41.3
engine="${CONTAINER_ENGINE:-$(command -v docker || command -v podman)}"
# `z`: SELinux relabel (podman on Fedora needs it; docker without SELinux ignores it).
out="$("$engine" run --rm -v "$PWD/k8s/security:/r:ro,z" "$image" \
        falco -V /etc/falco/falco_rules.yaml -V /r/falco-dgs-rules.yaml 2>&1)" || { echo "$out" | tail -30; exit 1; }
echo "$out" | grep -E "\.yaml: (Ok|Invalid)"
# "Ok" for BOTH files, explicitly: an empty run (wrong mount, no file) must not pass.
echo "$out" | grep -q "^/r/falco-dgs-rules.yaml: Ok" || { echo "falco: DGS rules not validated"; exit 1; }
echo "falco: DGS rules valid against the default ruleset"
