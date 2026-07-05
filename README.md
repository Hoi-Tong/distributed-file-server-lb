# Distributed File Server with Custom TCP Load Balancer

A self-hosted file storage service (upload/download/list files, like a mini Dropbox) made highly available by a custom-built TCP load balancer written in C. The load balancer distributes traffic across multiple backend file server instances, actively health-checks them, and automatically routes around failures — so the service stays available even if individual backend instances go down.

This project was built to develop and demonstrate practical skills in networking, systems programming, and infrastructure tooling: raw socket programming, concurrency, health checking, containerization, and Kubernetes orchestration.

## Why this project

Most "load balancer" tutorials are toy demos with no real backend behind them. This one has a genuine use case: personal cloud file storage that I can actually use, made reliable through the same load-balancing and failover patterns used in production infrastructure. The load balancer itself — not the file server — is the core engineering focus.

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
```

- **Clients only ever talk to the proxy** — never directly to a backend.
- **All backend instances share the same storage**, so it doesn't matter which instance serves a given request — the data is always consistent.
- **The proxy actively health-checks each backend** and removes/re-adds them from rotation automatically as they go down or recover.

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
- Reads backend addresses from environment variables, so the same binary works identically whether backends are local processes, Docker containers, or Kubernetes pods

See `proxy/iterations/` for the incremental build-up of this component (single-connection forwarding → threaded multi-client handling → round-robin pool → health checks), if you're curious how it evolved.

### Containerization (`docker-compose.yml`, `Dockerfile`s)
Each component has its own Dockerfile. `docker-compose.yml` wires together 3 file server containers, the proxy, a shared Docker volume, and a custom bridge network — so containers reach each other by service name (DNS) rather than IP.

### Kubernetes (`k8s/`)
Manifests deploying the same architecture on Kubernetes:
- Each backend is a separate Deployment + Service (`fileserver-a/b/c`), rather than one Deployment with 3 replicas — this preserves the proxy's own load-balancing logic instead of letting Kubernetes' built-in Service load-balancing take over that job.
- A PersistentVolume + PersistentVolumeClaim (`ReadWriteMany`) provides shared storage across all backend pods.
- The proxy is exposed via a NodePort Service so it's reachable from outside the cluster.

## Design decisions & tradeoffs

**Round-robin vs. least-connections**
Round-robin was chosen for simplicity and predictability — it distributes load evenly when requests are roughly uniform in cost, which fits this project's workload (file upload/download/list). Least-connections would better handle highly variable request durations (e.g., large vs. tiny file transfers) by routing to whichever backend currently has the fewest active connections, at the cost of needing to track live connection counts per backend. Noted as a possible extension.

**Thread-per-connection vs. epoll**
Thread-per-connection (with two threads per connection for bidirectional forwarding) was chosen for this implementation because it's simpler to reason about and debug, and sufficient at the connection volumes this project runs at. Its known limitation is that it doesn't scale well to thousands of concurrent connections, since each OS thread carries real memory and context-switching overhead. An event-driven model using `epoll` would scale further with a single thread managing many connections via non-blocking I/O, at the cost of significantly more complex state management (since you can no longer just block on `read()`/`write()` per connection). This is a natural next step for this project.

**Separate Deployments per backend in Kubernetes, instead of one Deployment with 3 replicas**
A single Deployment with `replicas: 3` behind one Service would let Kubernetes' own Service load-balancing handle traffic distribution — which would bypass the custom proxy entirely and defeat the point of the project. Separate Deployments and Services per backend instance ensure the proxy remains the actual load-balancing authority, matching how a real external load balancer sits in front of a backend fleet.

**`hostPath` PersistentVolume for shared storage**
Used because minikube is a single-node cluster, so all pods can reach the same host directory. This wouldn't be safe or portable on a real multi-node cluster — a production setup would use NFS, a cloud provider's `ReadWriteMany`-capable storage class, or an object store like S3 instead.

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

## Running it on Kubernetes (minikube)

```bash
minikube start --driver=docker
eval $(minikube docker-env)

docker build -t file-server:v1 ./file_server
docker build -t proxy:v1 ./proxy

kubectl apply -f k8s/storage.yaml
kubectl apply -f k8s/fileserver-a.yaml
kubectl apply -f k8s/fileserver-b.yaml
kubectl apply -f k8s/fileserver-c.yaml
kubectl apply -f k8s/proxy.yaml

kubectl get pods       # wait for all pods to be Running
minikube service proxy --url   # keep this terminal open; prints a local URL
```

Test (in a separate terminal, using the URL printed above):
```bash
curl http://<printed-url>/list
```

Simulate a failure:
```bash
kubectl get pods
kubectl delete pod <fileserver-b-pod-name>   # Kubernetes auto-replaces it; proxy detects both the outage and recovery
```

## Possible future work

- Event-driven concurrency using `epoll` instead of thread-per-connection
- Least-connections load balancing strategy
- TLS support (OpenSSL) for HTTPS
- Basic authentication on the file server
- A `/stats` endpoint reporting requests served per backend and current health status
- Deployment to a real cloud instance via Terraform
