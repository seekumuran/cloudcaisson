#pragma once

// Shared Service Contract documents for tests and benchmarks.

#include <string_view>

namespace blackbox::contracts::fixtures {

// A contract exercising every section of the schema.
inline constexpr std::string_view kFullYaml = R"yaml(# Inference gateway contract
apiVersion: blackbox/v1
kind: ServiceContract
metadata:
  name: inference-gateway
  labels:
    team: ml-platform
    example.com/tier: gold
spec:
  resources:
    cpu:
      cores: 2.5
      architecture: x86_64
    memory:
      size: 16GiB
    vram:
      size: 24GiB
      devices: 2
      vendor: nvidia
    nvme:
      - name: model-cache
        capacity: 1.5TiB
        mountPath: /var/lib/models
        minIops: 200000
      - name: scratch
        capacity: 512GiB
        mountPath: /scratch
        persistent: false
  network:
    hostname: gateway.ml.internal
    addresses: [10.0.4.17/24, "fd00:4::17/64"]
    ports:
      - name: http
        port: 8080
      - name: metrics
        port: 9100
        protocol: tcp
      - name: discovery
        port: 5353
        protocol: udp
  health:
    liveness:
      http:
        port: http
        path: /healthz
      period: 10s
      timeout: 2s
      failureThreshold: 3
    readiness:
      tcp:
        port: 9100
      initialDelay: 5s
      period: 5s
      timeout: 500ms
      successThreshold: 2
  failover:
    strategy: standby
    maxRestarts: 5
    restartWindow: 15m
    backoff:
      initial: 500ms
      max: 1m
      multiplier: 1.5
    standby:
      replicas: 2
      mode: hot
  dependencies:
    - feature-store
    - service: tracing
      optional: true
)yaml";

// The same contract as kFullYaml, in JSON.
inline constexpr std::string_view kFullJson = R"json({
  "apiVersion": "blackbox/v1",
  "kind": "ServiceContract",
  "metadata": {
    "name": "inference-gateway",
    "labels": {"team": "ml-platform", "example.com/tier": "gold"}
  },
  "spec": {
    "resources": {
      "cpu": {"cores": 2.5, "architecture": "x86_64"},
      "memory": {"size": "16GiB"},
      "vram": {"size": "24GiB", "devices": 2, "vendor": "nvidia"},
      "nvme": [
        {"name": "model-cache", "capacity": "1.5TiB", "mountPath": "/var/lib/models", "minIops": 200000},
        {"name": "scratch", "capacity": "512GiB", "mountPath": "/scratch", "persistent": false}
      ]
    },
    "network": {
      "hostname": "gateway.ml.internal",
      "addresses": ["10.0.4.17/24", "fd00:4::17/64"],
      "ports": [
        {"name": "http", "port": 8080},
        {"name": "metrics", "port": 9100, "protocol": "tcp"},
        {"name": "discovery", "port": 5353, "protocol": "udp"}
      ]
    },
    "health": {
      "liveness": {
        "http": {"port": "http", "path": "/healthz"},
        "period": "10s", "timeout": "2s", "failureThreshold": 3
      },
      "readiness": {
        "tcp": {"port": 9100},
        "initialDelay": "5s", "period": "5s", "timeout": "500ms", "successThreshold": 2
      }
    },
    "failover": {
      "strategy": "standby",
      "maxRestarts": 5,
      "restartWindow": "15m",
      "backoff": {"initial": "500ms", "max": "1m", "multiplier": 1.5},
      "standby": {"replicas": 2, "mode": "hot"}
    },
    "dependencies": ["feature-store", {"service": "tracing", "optional": true}]
  }
}
)json";

// A minimal valid contract with two declared ports; error tests extend or edit it.
inline constexpr std::string_view kBaseYaml = R"yaml(apiVersion: blackbox/v1
kind: ServiceContract
metadata:
  name: svc
spec:
  resources:
    cpu:
      cores: 1
    memory:
      size: 1GiB
  network:
    hostname: svc.internal
    ports:
      - name: http
        port: 8080
      - name: dns
        port: 53
        protocol: udp
)yaml";

}  // namespace blackbox::contracts::fixtures
