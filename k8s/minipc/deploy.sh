#!/bin/bash
# The test server (one k3s machine): ./deploy.sh build | images | apply | status
#   build   the images, here, with podman (stored in $STORE, not in /home)
#   images  send them, as the `deploy` account, and restart what uses them
#   apply   secrets that are missing + every manifest, as root (it creates roles)
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); DGS=$(cd "$HERE/../.." && pwd); API=${API:-$DGS/../survival-api}; WEB=${WEB:-$DGS/../florem}
HOST=${HOST:-192.168.0.22}; STORE=${STORE:-/mnt/ssd/containers}
RULES=${RULES:-$DGS/../Survival/build/libharuka_rules.so}
MATERIALS=${MATERIALS:-$DGS/../Survival/assets/data/materials.json}   # the game's table, next to its rules
at() { local u=$1; shift; ssh -C -o BatchMode=yes -o IdentitiesOnly=yes -o ServerAliveInterval=15 -i ~/.ssh/minipc_"$u" "$u@$HOST" "$@"; }
P() { TMPDIR=$STORE/tmp taskset -c 0-5 nice -n 10 podman --root "$STORE/root" "$@"; }
NODES="head-server zone-node validador-node persistence-node social-node world-node login-node"

rules() {   # the game's rules module on top of the zone and the validator
    local c; c=$(mktemp -d "$STORE/tmp/rules.XXXX"); cp "$RULES" "$c/"; cp "$MATERIALS" "$c/materials.json"
    for x in "zone-node zone_node" "validador-node validador_node"; do set -- $x
        P build --format docker -f "$HERE/Dockerfile.rules" --build-arg NODE=localhost/dgs-$1:latest --build-arg BIN=$2 -t dgs-$1:survival "$c"
    done
}
web() {     # florem's web: the API is this same site; the login, its own port
    (cd "$WEB" && VITE_LOGIN_URL="https://login.florem.net:24443,https://$HOST:24443" VITE_API_URL="" VITE_CDN_URL="/cdn" npx vite build --outDir "$STORE/tmp/florem-web" --emptyOutDir)
    P build --format docker -f "$HERE/Dockerfile.web" -t florem-web:local "$STORE/tmp/florem-web"
}
case "${1:-}" in
build)
    mkdir -p "$STORE"/{root,tmp}; cd "$DGS"
    P build --format docker -f docker/Dockerfile.base -t dgs-base:latest .
    for n in $NODES; do P build --format docker -f "docker/Dockerfile.${n//-/_}" -t "dgs-$n:latest" .; done
    rules
    P pull docker.io/drogonframework/drogon
    P build --format docker -t survival-api:local "$API"
    web ;;
node)    # ./deploy.sh node social-node persistence-node    only those
    shift; cd "$DGS"; P build --format docker -f docker/Dockerfile.base -t dgs-base:latest .
    for n in "$@"; do P build --format docker -f "docker/Dockerfile.${n//-/_}" -t "dgs-$n:latest" .; done ;;
api) P build --format docker -t survival-api:local "$API" ;;
rules) rules ;;
web) web ;;
images)
    list=(); only=${2:-}; d=${only%:*}; d=${d#dgs-}; [ "$d" = zone-node ] || d=${d%-node}   # ./deploy.sh images florem-web: just that one
    for i in dgs-{head-server,persistence-node,social-node,world-node,login-node}:latest dgs-{zone-node,validador-node}:survival survival-api:local florem-web:local; do
        [[ $i == "$only"* ]] || continue
        P image exists "localhost/$i" || { echo "not built yet, skipped: $i"; continue; }
        P tag "localhost/$i" "docker.io/library/$i"; list+=("docker.io/library/$i")   # the name k3s looks for
    done
    P save --format docker-archive -m "${list[@]}" | at deploy sudo -n /usr/local/sbin/import-game-images
    at deploy 'export KUBECONFIG=~/.kube/config; d=$(/usr/local/bin/kubectl get deploy -o name | grep -v postgres | grep "/'"$d"'"); [ -z "$d" ] || /usr/local/bin/kubectl rollout restart $d' ;;
apply)
    k() { kubectl kustomize --load-restrictor LoadRestrictionsNone "$1"; }
    at root /usr/local/bin/kubectl apply -f - < "$DGS/k8s/namespace.yaml"
    at root bash -s < "$HERE/secrets.sh"
    k "$HERE" | at root /usr/local/bin/kubectl apply -f -
    k "$API/k8s/minipc" | at root /usr/local/bin/kubectl apply -f -
    at root '/usr/local/bin/kubectl -n dgs rollout status deploy/postgres --timeout=120s >/dev/null; for i in $(seq 30); do /usr/local/bin/kubectl -n dgs exec deploy/postgres -- pg_isready -q -h 127.0.0.1 -U survival && break; sleep 2; done; /usr/local/bin/kubectl -n dgs exec -i deploy/postgres -- psql -q -U survival -v ON_ERROR_STOP=1' < "$API/db/schema.sql" ;;
role)    # ./deploy.sh role <account of the game> admin|moderator|editor|player
    [[ ${2:-} =~ ^[A-Za-z0-9_.@-]+$ && ${3:-} =~ ^(admin|moderator|editor|player)$ ]] || { echo "usage: $0 role <account> admin|moderator|editor|player"; exit 2; }
    uuid=$(at deploy 'export KUBECONFIG=~/.kube/config; /usr/local/bin/kubectl exec deploy/login -- cat /var/lib/dgs/accounts.db' | awk -v n="$2" '$1 == n { print $2 }')
    [[ $uuid =~ ^[0-9]+$ ]] || { echo "there is no account called $2"; exit 1; }
    if [ "$3" = player ]; then sql="DELETE FROM staff WHERE uuid = $uuid"
    else sql="INSERT INTO staff (uuid, role) VALUES ($uuid, '$3') ON CONFLICT (uuid) DO UPDATE SET role = '$3', granted_by = NULL, since = now()"; fi
    echo "$sql" | at deploy 'export KUBECONFIG=~/.kube/config; /usr/local/bin/kubectl exec -i deploy/postgres -- psql -U survival -v ON_ERROR_STOP=1' && echo "$2 ($uuid): $3" ;;
password)    # ./deploy.sh password <account of the game>    a new one for who forgot it; asked here, never shown
    [[ ${2:-} =~ ^[A-Za-z0-9_.@-]+$ ]] || { echo "usage: $0 password <account>"; exit 2; }
    if [ -t 0 ]; then read -rsp "New password: " pw; echo; else read -r pw; fi
    printf '%s\n' "$pw" | at deploy "export KUBECONFIG=~/.kube/config; /usr/local/bin/kubectl exec -i deploy/login -- login_node --set-password '$2' && /usr/local/bin/kubectl rollout restart deploy/login" ;;
release)    # ./deploy.sh release game|launcher <version> <files>…    to the CDN; the list changes last, with everything in its place
    what=${2:-}; version=${3:-}; shift 3 || { echo "usage: $0 release game|launcher <version> <files>…"; exit 2; }
    cdn() { at deploy "export KUBECONFIG=~/.kube/config; /usr/local/bin/kubectl exec -i deploy/cdn -c publish -- sh -c '$1'"; }
    # The game also goes file by file (release.py --tree): only what the server does not have yet is sent, and launchers
    # that have a version download only what changed.
    trees=""; [ "$what" = game ] && {
        cdn "test ! -e /files/game/$version" < /dev/null || { echo "game $version is already published, and a version is never changed: raise the number"; exit 1; }
        out=$(mktemp -d); have=$(mktemp); cdn 'ls /files/game/blobs 2>/dev/null || true' < /dev/null > "$have"
        for f in "$@"; do
            case "$f" in *linux-x86_64.tar.gz) s=linux ;; *windows-x86_64.zip) s=windows ;; *) continue ;; esac
            trees+=$(python3 "$HERE/release.py" --tree "$out" "$s" "$f")$'\n'
        done
        (cd "$out" && mkdir -p "$version" && mv files-*.json "$version"/ && find blobs -type f | sort | grep -vxF -f <(sed 's|^|blobs/|' "$have") > new.txt || true)
        echo "files new on the server: $(wc -l < "$out/new.txt") ($(cd "$out" && cat new.txt | xargs -r du -cb | tail -n 1 | cut -f1) bytes)"
        (cd "$out" && tar -c -T new.txt "$version") | cdn "mkdir -p /files/game.part && tar -x -C /files/game.part && mkdir -p /files/game/blobs && for b in /files/game.part/blobs/*.gz; do [ -e \"\$b\" ] && mv \"\$b\" /files/game/blobs/; done; mv /files/game.part/$version /files/game/$version.tree && rm -rf /files/game.part"
        rm -rf "$out" "$have"
    }
    list=$(mktemp); cdn 'cat /files/latest.json 2>/dev/null || true' < /dev/null | TREES="$trees" python3 "$HERE/release.py" "$what" "$version" "$@" > "$list"
    for f in "$@"; do
        to="/files/$what/$version/$(basename "$f")"; echo "$to"
        cdn "mkdir -p /files/$what/$version && cat > $to.part && mv $to.part $to" < "$f"
        [ "$(cdn "sha256sum $to" < /dev/null | cut -d' ' -f1)" = "$(sha256sum "$f" | cut -d' ' -f1)" ] || { echo "it did not arrive whole: $to"; exit 1; }
    done
    [ "$what" = game ] && cdn "mkdir -p /files/game/$version && mv /files/game/$version.tree/* /files/game/$version/ && rmdir /files/game/$version.tree" < /dev/null
    cdn 'cat > /files/latest.json.part && mv /files/latest.json.part /files/latest.json' < "$list"; rm "$list"; echo "published: $what $version" ;;
status) at andoni 'export KUBECONFIG=~/.kube/config; /usr/local/bin/kubectl get pods,svc,ingress -n dgs; /usr/local/bin/kubectl get pods -n dgs-monitoring' ;;
*) echo "usage: $0 build | node <name>… | api | rules | web | images [name] | role <account> <role> | password <account> | release game|launcher <version> <files>… | apply | status"; exit 2 ;;
esac
