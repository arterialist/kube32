# Security policy

## Supported versions

Security updates cover the [latest stable release](https://github.com/arterialist/kube32/releases/latest) and the `main` branch. Upgrade older installations to the latest stable version.

## Deployment model

The API server (port 6443) serves automatic self-signed ECDSA P-256 TLS multiplexed with plain HTTP (boards enable TLS automatically; `kube32-sim` enables it with `--tls`). Bearer-token authentication is available for the API server and is disabled by default (`K32_CMD:TOKEN:<token>`). The Ingress (port 80) serves plain HTTP. Run kube32 clusters on trusted networks only.

Use [separate worker credentials](docs/cluster-access.md#enroll-a-worker) on authenticated clusters. A compromised worker can access its assigned Pods and their referenced Secrets. Treat inventory and status as reports from that worker. An administrator token copied to a legacy worker grants full cluster access. Rotate shared tokens after enrollment.

Revoke a lost board with `kubectl delete workercredential <node>`. This blocks new authenticated requests and control-plane callbacks. It cannot stop a disconnected board, erase data from flash or recover Secrets that the board has already read. Rotate affected application Secrets too.

## Reporting a vulnerability

Do not report security vulnerabilities in public GitHub issues.

Report vulnerabilities privately through GitHub Security Advisories. Open the repository Security tab and select Report a vulnerability.

Include the following details in your report:

- Affected component and commit hash.
- Configuration required to trigger the issue.
- Steps or a minimal manifest to reproduce the issue.
- Impact of the vulnerability.

You will receive an initial response within 7 days.
