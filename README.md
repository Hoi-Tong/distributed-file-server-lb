# Distributed File Server with Custom TCP Load Balancer
 
A self-hosted file storage service (upload/download/list files, like a mini Dropbox) made highly available by a custom-built TCP load balancer written in C. The load balancer distributes traffic across multiple backend file server instances, actively health-checks them, and automatically routes around failures — so the service stays available even if individual backend instances go down. The system is deployed on Kubernetes via a templated Helm chart, provisioned declaratively with Terraform, and monitored with a Prometheus + Grafana observability stack.
 
This project was built to develop and demonstrate practical skills in networking, systems programming, and infrastructure tooling: raw socket programming, concurrency, health checking, containerization, orchestration, infrastructure as code, and observability.
 
## Why this project
 
Most "load balancer" tutorials are toy demos with no real backend behind them. This one has a genuine use case: personal cloud file storage that I can actually use, made reliable through the same load-balancing, failover, and observability patterns used in production infrastructure. The load balancer itself — not the file server — is the core engineering focus.
 
## Architecture
 
```
                    ┌─────────────┐
   Client  ───────► │   Proxy /   │
  (curl, browser)    │ Load Balancer│  (C, TCP, custom-built)
                    └──────┬──────┘
                           │  round-robin,
                           │  health-checked
              ┌────────────┼────────────┐
              ▼            ▼            ▼
        ┌──────────┐ ┌──────────┐ ┌──────────┐
        │ Backend A│ │ Backend B│ │ Backend C│   (Flask file servers)
        └────┬─────┘ └────┬─────┘ └────┬─────┘
             │            │            │
             └────────────┼────────────┘
                           ▼
                  ┌──────────────────┐
                  │  Shared Storage   │
                  │ (volume / PVC)    │
                  └──────────────────┘
 
   Prometheus ──scrapes──► Proxy /metrics
        │
        ▼
   Grafana (dashboards: backend health, request rate)
```
 
- **Clients only ever talk to the proxy** — never directly to a backend.
- **All backend instances share the same storage**, so it doesn't matter which instance serves a given request — the data is always consistent.
- **The proxy actively health-checks each backend** and removes/re-adds them from rotation automatically as they go down or recover.
- **Prometheus scrapes live metrics directly from the proxy**, and **Grafana visualizes them**, making the system's reliability behavior observable rather than just asserted.
## Components
 
### File server (`file_server/`)
A Flask app exposing:
- `POST /upload` — upload a file
- `GET /download/<filename>` — download a file
- `GET /list` — list stored files
- `GET /health` — health check endpoint used by the proxy
Run as multiple identical instances, each pointed at the same shared storage location.
 
### TCP proxy / load balancer (`proxy/`)
A load balancer written from scratch in C, with no external networking libraries. It:
- Accepts incoming TCP connections and forwards them to a backend
- Distributes connections across backends using **round-robin**
- Handles **multiple simultaneous clients concurrently** via thread-per-connection, with each connection's two directions (client→backend, backend→client) handled by separate threads for true bidirectional forwarding
- Runs a background thread that **actively health-checks** each backend on an interval, marking them alive/dead and adjusting routing accordingly
- Exposes a **Prometheus-format `/metrics` endpoint** (on a dedicated port) reporting per-backend health status and request counts, served by a small independent HTTP listener thread
- Reads backend addresses from environment variables, so the same binary works identically whether backends are local processes, Docker containers, or Kubernetes pods
See `proxy/iterations/` for the incremental build-up of this component (single-connection forwarding → threaded multi-client handling → round-robin pool → health checks → metrics), if you're curious how it evolved.
 
### Containerization (`docker-compose.yml`, `Dockerfile`s)
Each component has its own Dockerfile. `docker-compose.yml` wires together 3 file server containers, the proxy, a shared Docker volume, and a custom bridge network — so containers reach each other by service name (DNS) rather than IP.
 
### Kubernetes via Helm (`filelb/`)
The Kubernetes deployment is packaged as a Helm chart rather than raw manifests, so it's configurable and reusable instead of hardcoded:
- Each backend is a separate Deployment + Service (`fileserver-1/2/3`), templated from a single set of instance definitions in `values.yaml` — rather than one Deployment with 3 replicas, which would preserve the proxy's own load-balancing logic instead of letting Kubernetes' built-in Service load-balancing take over that job.
- A PersistentVolume + PersistentVolumeClaim (`ReadWriteMany`) provides shared storage across all backend pods.
- The proxy is exposed via a NodePort Service on two named ports — one for client traffic, one for the `/metrics` endpoint.
- Values like image tags and storage size are configurable per-deployment via `values.yaml` or `--set` overrides, rather than being hardcoded into the manifests.
### Infrastructure as code (`terraform/`)
Terraform manages the Helm release declaratively via the Kubernetes and Helm providers, pointed at the local cluster's kubeconfig. Instead of running ad hoc `helm upgrade` commands, infrastructure changes go through a standard `terraform plan` / `terraform apply` cycle, giving a preview of exactly what will change before it happens. Currently scoped to managing the local Kubernetes deployment; extending this to provision real cloud infrastructure (a VPC and compute) is a planned next step — see Future Work.
 
### Observability (Prometheus + Grafana)
- **Prometheus**, deployed via its official Helm chart, scrapes the proxy's `/metrics` endpoint on an interval and stores the time-series data.
- **Grafana**, also deployed via its official Helm chart, connects to Prometheus as a data source and renders live dashboards: backend health over time (state timeline) and request rate per backend (`rate(proxy_requests_total[5m])`).
- This turns the proxy's internal health-check logic from "logged to stdout" into something externally observable and queryable — and makes failover events (a backend dying, being detected, and traffic rerouting) visible on a dashboard in real time, rather than only inferable from logs.
## Design decisions & tradeoffs
 
**Round-robin vs. least-connections**
Round-robin was chosen for simplicity and predictability — it distributes load evenly when requests are roughly uniform in cost, which fits this project's workload (file upload/download/list). Least-connections would better handle highly variable request durations (e.g., large vs. tiny file transfers) by routing to whichever backend currently has the fewest active connections, at the cost of needing to track live connection counts per backend. Noted as a possible extension.
 
**Thread-per-connection vs. epoll**
Thread-per-connection (with two threads per connection for bidirectional forwarding) was chosen for this implementation because it's simpler to reason about and debug, and sufficient at the connection volumes this project runs at. Its known limitation is that it doesn't scale well to thousands of concurrent connections, since each OS thread carries real memory and context-switching overhead. An event-driven model using `epoll` would scale further with a single thread managing many connections via non-blocking I/O, at the cost of significantly more complex state management. This is a natural next step for this project.
 
**Separate Deployments per backend in Kubernetes, instead of one Deployment with 3 replicas**
A single Deployment with `replicas: 3` behind one Service would let Kubernetes' own Service load-balancing handle traffic distribution — which would bypass the custom proxy entirely and defeat the point of the project. Separate Deployments and Services per backend instance, templated via Helm's `range`, ensure the proxy remains the actual load-balancing authority, matching how a real external load balancer sits in front of a backend fleet.
 
**`hostPath` PersistentVolume for shared storage**
Used because minikube is a single-node cluster, so all pods can reach the same host directory. This wouldn't be safe or portable on a real multi-node cluster — a production setup would use NFS, a cloud provider's `ReadWriteMany`-capable storage class, or an object store like S3 instead. It also has a concrete limitation encountered during development: unlike dynamically-provisioned volumes, a `hostPath`-backed PVC cannot be resized in place through Kubernetes — the storage class must support resize, which `hostPath` does not.
 
**A dedicated port/thread for `/metrics` rather than parsing it into the main proxy loop**
The main proxy on port 8080 is a raw TCP byte-forwarder — it never parses HTTP itself, by design, since that keeps it protocol-agnostic and simple. Rather than teaching the core forwarding path to understand HTTP just to serve one endpoint, `/metrics` is served by a small, separate, dedicated HTTP listener thread on its own port. This keeps the core proxy logic unchanged and isolates the metrics-serving code as an independent concern.
 
**Terraform scoped to local Kubernetes management for now, not cloud provisioning**
Terraform's Kubernetes/Helm providers manage the existing minikube deployment declaratively, which demonstrates the infrastructure-as-code workflow (plan/apply, state, import) without requiring paid cloud resources. Extending Terraform to provision a real VPC and compute (e.g., on AWS) is planned as a follow-up once cloud account setup is complete — see Future Work.
 
## Running it locally (without containers)
 
```bash
# Terminal 1-3: start three file server instances
cd file_server
python3 -m venv .venv && source .venv/bin/activate
pip install -r requirements.txt
INSTANCE_ID=A python app.py 5001
INSTANCE_ID=B python app.py 5002
INSTANCE_ID=C python app.py 5003
 
# Terminal 4: compile and run the proxy
cd proxy
gcc -o proxy proxy_v4.c -lpthread
BACKEND_1=127.0.0.1:5001 BACKEND_2=127.0.0.1:5002 BACKEND_3=127.0.0.1:5003 ./proxy
 
# Terminal 5: test it
curl http://localhost:8080/list
curl -F "file=@/etc/hostname" http://localhost:8080/upload
curl http://localhost:9090/metrics
```
 
## Running it with Docker Compose
 
```bash
docker compose up --build
```
 
Test:
```bash
curl http://localhost:8080/list
```
 
Simulate a failure:
```bash
docker ps                              # find a fileserver container name
docker stop <container-name>           # proxy detects this within ~3s, routes around it
docker start <container-name>          # proxy detects recovery, adds it back
```
 
Shut down:
```bash
docker compose down
```
 
## Running it on Kubernetes via Helm + Terraform (minikube)
 
```bash
minikube start --driver=docker
eval $(minikube docker-env)
 
docker build -t file-server:v1 ./file_server
docker build -t proxy:v1 ./proxy
 
cd terraform
terraform init
terraform apply
```
 
Check status:
```bash
kubectl get pods
```
 
Access the proxy:
```bash
minikube service proxy --url
```
 
Simulate a failure:
```bash
kubectl get pods
kubectl delete pod <fileserver-2-pod-name>   # Kubernetes auto-replaces it; proxy detects both the outage and recovery
```
 
## Monitoring with Prometheus + Grafana
 
```bash
helm repo add prometheus-community https://prometheus-community.github.io/helm-charts
helm repo add grafana https://grafana.github.io/helm-charts
helm repo update
 
helm install prometheus prometheus-community/prometheus --set server.persistentVolume.enabled=false
helm install grafana grafana/grafana --set persistence.enabled=false --set adminPassword=admin123
```
 
Access Grafana:
```bash
kubectl port-forward deployment/grafana 3001:3000
```
Visit `http://localhost:3001`, log in with `admin` / `admin123`, add Prometheus (`http://prometheus-server`) as a data source, and build panels querying `backend_health` and `rate(proxy_requests_total[5m])`.
 
## Possible future work
 
- Provision real cloud infrastructure (VPC, compute) via Terraform, extending beyond local Kubernetes management
- Event-driven concurrency using `epoll` instead of thread-per-connection
- Least-connections load balancing strategy
- TLS support (OpenSSL) for HTTPS
- Basic authentication on the file server
- Deployment to a real cloud instance via Terraform
