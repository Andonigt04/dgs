#!/usr/bin/env bash
# Installs the security tooling at PINNED versions, each verified against a PINNED sha256.
#
# Not their GitHub Actions: an action referenced by tag runs whatever that tag points at today, and a
# tag can be moved — which is exactly what happened to `aquasecurity/trivy-action` in 2026, when its
# tags were re-pointed at a credential stealer. A version plus a hash written here cannot be moved
# by anybody but a commit to this repository.
#
# The hashes are the ones the projects publish in their release checksum files, cross-checked on
# download (28-11-2026). To upgrade: change the version AND the hash, from the release's checksums.
#
# usage: tools/ci/install_tools.sh [dest-dir] [tool...]     (default dest ~/.local/bin, all tools)
set -euo pipefail

dest="${1:-$HOME/.local/bin}"; shift || true
mkdir -p "$dest"
work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT

#        name          version   sha256                                                            url
TOOLS=(
  "gitleaks         8.30.1   551f6fc83ea457d62a0d98237cbad105af8d557003051f41f3e7ca7b3f2470eb  https://github.com/gitleaks/gitleaks/releases/download/v8.30.1/gitleaks_8.30.1_linux_x64.tar.gz"
  "trivy            0.76.2   bc0fc726e017b8927a62b2d3531d7a84ee01769daf5c99ed866dced54089fdbf  https://github.com/aquasecurity/trivy/releases/download/v0.76.2/trivy_0.76.2_Linux-64bit.tar.gz"
  "kubescape        4.0.21   f901b27b3143441eff8a1c57216794b0765df6e322fd62fb82f81c1c314086ae  https://github.com/kubescape/kubescape/releases/download/v4.0.21/kubescape_4.0.21_linux_amd64.tar.gz"
  "kube-bench       0.16.0   82dbc7e598740dc9344d41f8ad0b8210d57c4c00bdb2c5f1d8a69a2b98baddcf  https://github.com/aquasecurity/kube-bench/releases/download/v0.16.0/kube-bench_0.16.0_linux_amd64.tar.gz"
  "actionlint       1.7.12   8aca8db96f1b94770f1b0d72b6dddcb1ebb8123cb3712530b08cc387b349a3d8  https://github.com/rhysd/actionlint/releases/download/v1.7.12/actionlint_1.7.12_linux_amd64.tar.gz"
  "kyverno          1.20.0   06b8f3ca7b5626473be8fb4d343ad54ab84e317142766f72420e7d44b80942e2  https://github.com/kyverno/kyverno/releases/download/v1.20.0/kyverno-cli_v1.20.0_linux_x86_64.tar.gz"
  "toxiproxy-server 2.13.0   bf529e8bb9a05cd293f45a3f1d0aa66ff9469680dcdca7e0ebeae21f1b83de89  https://github.com/Shopify/toxiproxy/releases/download/v2.13.0/toxiproxy-server-linux-amd64"
  "toxiproxy-cli    2.13.0   0cab3a7262ffed75dd4cadfbd69ecc3f0a80e8c10adbc925bac67552b620ced8  https://github.com/Shopify/toxiproxy/releases/download/v2.13.0/toxiproxy-cli-linux-amd64"
)
# testssl.sh is a shell script, pinned by git COMMIT (a tag can move, a commit cannot).
TESTSSL_COMMIT=b6a951d40a5e9d32c51c54b2ebcfaa044d3d9efa   # v3.2.1

selected=("$@")

for row in "${TOOLS[@]}"; do
  read -r name version sha url <<<"$row"
  if [ ${#selected[@]} -gt 0 ] && ! printf '%s\n' "${selected[@]}" | grep -qx "$name"; then continue; fi
  file="$work/$(basename "$url")"
  curl -fsSL --retry 3 -o "$file" "$url"
  echo "$sha  $file" | sha256sum -c --quiet - || { echo "CHECKSUM MISMATCH for $name $version" >&2; exit 1; }
  case "$file" in
    *.tar.gz) tar -xzf "$file" -C "$work"; bin="$work/$name"; [ -f "$bin" ] || bin="$(find "$work" -maxdepth 2 -type f -name "$name*" ! -name '*.tar.gz' | head -1)";;
    *)        bin="$file";;
  esac
  install -m 0755 "$bin" "$dest/$name"
  echo "installed $name $version -> $dest/$name"
done

if [ ${#selected[@]} -eq 0 ] || printf '%s\n' "${selected[@]}" | grep -qx testssl.sh; then
  tdir="${TESTSSL_DIR:-$HOME/.local/opt/testssl.sh}"
  rm -rf "$tdir"; mkdir -p "$(dirname "$tdir")"
  git init -q "$tdir"
  git -C "$tdir" fetch -q --depth 1 https://github.com/testssl/testssl.sh.git "$TESTSSL_COMMIT"
  git -C "$tdir" checkout -q FETCH_HEAD
  ln -sf "$tdir/testssl.sh" "$dest/testssl.sh"
  echo "installed testssl.sh @ $TESTSSL_COMMIT -> $dest/testssl.sh"
fi
