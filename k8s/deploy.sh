#!/bin/bash
set -e

echo "=== Building images in minikube ==="
eval $(minikube docker-env)

docker build -f docker/Dockerfile.base -t dgs-base .
docker build -f docker/Dockerfile.head_server    -t dgs-head-server:latest .
docker build -f docker/Dockerfile.zone_node      -t dgs-zone-node:latest .
docker build -f docker/Dockerfile.validador_node -t dgs-validador-node:latest .
docker build -f docker/Dockerfile.persistence_node -t dgs-persistence-node:latest .
docker build -f docker/Dockerfile.social_node    -t dgs-social-node:latest .
docker build -f docker/Dockerfile.world_node     -t dgs-world-node:latest .
docker build -f docker/Dockerfile.login_node     -t dgs-login-node:latest .

echo "=== Applying manifests ==="
kubectl apply -f k8s/namespace.yaml

# cert-manager issues and rotates one certificate per node (mutual TLS between nodes).
if ! kubectl get crd certificates.cert-manager.io >/dev/null 2>&1; then
  echo "cert-manager is not installed:"
  echo "  helm install cert-manager jetstack/cert-manager -n cert-manager --create-namespace --set crds.enabled=true"
  exit 1
fi
kubectl apply -f k8s/tls/
kubectl -n dgs wait --for=condition=Ready certificate --all --timeout=120s

# Admission policies (Kyverno), if Kyverno is installed. Applied BEFORE the workloads they judge.
if kubectl get crd validatingpolicies.policies.kyverno.io >/dev/null 2>&1; then
  kubectl apply -f k8s/policies/pod-security.yaml
else
  echo "(Kyverno not installed: admission policies NOT enforced — CI still checks them offline)"
fi

kubectl apply -f k8s/mongodb/
kubectl apply -f k8s/head-server/
kubectl apply -f k8s/zone-node/
kubectl apply -f k8s/validador/
kubectl apply -f k8s/persistence/
kubectl apply -f k8s/social/
kubectl apply -f k8s/world/
kubectl apply -f k8s/login/
# Default-deny + the flows the nodes open. Only ENFORCED by a policy-aware CNI (Cilium / Calico).
kubectl apply -f k8s/network/

# Monitoring: Prometheus scrapes every node's /metrics (:9464), Grafana shows the "DGS overview".
kubectl apply -f k8s/monitoring/prometheus.yaml    # creates the dgs-monitoring namespace first
if ! kubectl -n dgs-monitoring get secret grafana-admin >/dev/null 2>&1; then
  kubectl -n dgs-monitoring create secret generic grafana-admin \
      --from-literal=password="$(head -c 24 /dev/urandom | base64)"
  echo "Grafana admin password: kubectl -n dgs-monitoring get secret grafana-admin -o jsonpath='{.data.password}' | base64 -d"
fi
kubectl apply -f k8s/monitoring/grafana.yaml
kubectl apply -f k8s/monitoring/policies.yaml
echo "Grafana: kubectl -n dgs-monitoring port-forward svc/grafana 3000  →  http://localhost:3000"

# Runtime security (Falco + the DGS rules, k8s/security/). Helm-managed, so it is not applied here.
if ! kubectl get ns falco >/dev/null 2>&1; then
  echo "(Falco not installed: no runtime detection. Install with:"
  echo "   helm install falco falcosecurity/falco -n falco --create-namespace -f k8s/security/falco-values.yaml \\"
  echo "        --set-file 'customRules.dgs-rules\\.yaml=k8s/security/falco-dgs-rules.yaml')"
fi

echo "=== Estado del cluster ==="
kubectl get pods -n dgs
