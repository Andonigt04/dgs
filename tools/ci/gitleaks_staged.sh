#!/usr/bin/env sh
# pre-commit hook: scan what is STAGED for secrets with the pinned gitleaks.
command -v gitleaks >/dev/null 2>&1 || PATH="$HOME/.local/bin:$PATH"
command -v gitleaks >/dev/null 2>&1 || { echo "gitleaks missing -> tools/ci/install_tools.sh ~/.local/bin gitleaks"; exit 1; }
exec gitleaks git --pre-commit --staged --redact --no-banner -v
