# Cluster access

The API server listens on port 6443. Port 6443 serves both TLS and plain HTTP on the same port by inspecting the first bytes of each connection, and supports HTTP/1.1 keep-alive over TLS (up to 4 idle TLS sessions within 16 total idle connections, closing the oldest first). Bearer token authentication is off by default.

## Plain HTTP kubeconfig

When authentication is disabled, configure `kubectl` to use `http://` with no credentials:

```sh
kubectl config set-cluster kube32 --server=http://<control-plane-ip>:6443
kubectl config set-context kube32 --cluster=kube32
kubectl config use-context kube32
```

## Bearer token authentication

[Install the control board certificate on each worker](#worker-https) before giving it a bearer token. Then set the same bearer token on the control plane and on each worker over the USB serial console at 115200 baud.

```
K32_CMD:TOKEN:<token>
```

Tokens must be 16 to 128 printable ASCII characters without spaces. The command stores the token in the `k32` NVS namespace, returns `K32_OK token stored, rebooting`, and reboots the board.

Control plane and worker nodes read the `token` NVS key at boot. This token grants full administrative access. Each kubelet sends it when talking to the API server. Keep the cluster on a trusted, isolated network. A worker using HTTP sends this credential in clear text. Rotate any token previously used over HTTP.

If the board cannot open its settings or read a configured credential, it stops startup and reports the error on the serial console. Check the flash layout and NVS before resetting anything. An erased NVS partition loses the token, private key and certificate. An absent token starts the API with authentication disabled.

To disable authentication on a board, run:

```
K32_CMD:TOKEN:off
```

On the host simulator, pass `--token <token>` or set the `KUBE32_API_TOKEN` environment variable.

### Exempt endpoints

The following paths answer without credentials even when a token is configured:

- `/healthz`, `/livez`, `/readyz`, and subpaths such as `/readyz/ping`
- `/version`

With authentication enabled, other API requests return `401 Unauthorized` with a Kubernetes `Status` body when the credential is missing, expired or invalid. A valid identity without permission receives `403 Forbidden`.

## TLS on the API port

`kubectl` only sends bearer tokens over `https://` connections.

At first boot, a control plane board generates an ECDSA P-256 key and a self-signed X.509 certificate, and stores them in NVS under `tls_key` and `tls_crt`. The certificate has Subject `CN=kube32-apiserver,O=kube32` and Subject Alternative Names for `kube32-apiserver`, `localhost`, the node name, `127.0.0.1`, and the node IP address at generation time.

To export the certificate, send `K32_CMD:CERT` over the control plane's serial console:

```
K32_CMD:CERT
```

The console prints each line prefixed with `K32_CERT `, followed by `K32_OK cert`:

```
K32_CERT -----BEGIN CERTIFICATE-----
K32_CERT ...
K32_CERT -----END CERTIFICATE-----
K32_OK cert
```

Strip the `K32_CERT ` prefix and save the PEM block to a file such as `kube32-ca.pem`.

On the host simulator, pass `kube32-sim --tls` to enable TLS on port 6443 (compiled in by default when OpenSSL 3 is found on the host). The simulator writes DER-encoded `key.der` and `cert.der` under `<data-dir>/kube32/tls/`, with `127.0.0.1` as its only IP SAN (omitting `--node-ip`), so LAN connections require `--tls-server-name=kube32-apiserver`.

## Worker HTTPS

Use a trusted USB connection to transfer the control board's **public** certificate. Replace the device names with your serial ports. Close any console or gateway already using the port.

```sh
kube32 console --port /dev/ttyACM0 --export-ca kube32-ca.pem
kube32 console --port /dev/ttyACM1 --api-ca kube32-ca.pem
```

1. The first command reads `K32_CMD:CERT` on the control plane. It writes a new PEM file and prints its SHA-256 fingerprint.
2. Run the second command on each worker. Compare the printed fingerprint with the one from the control plane. The worker validates the certificate, stores it under `api_ca` in NVS and reboots.
3. Open `kube32 console --port /dev/ttyACM1`. Send `K32_CMD:STATUS` and check for `role=worker` and `api_tls=on`. The separate `tls` field describes the local API server. A worker can show `tls=off` even when it connects over HTTPS.
4. Set the [administrator credential](#bearer-token-authentication) over serial. After reboot check `auth=token` and `api_tls=on`. From an authenticated client, check `kubectl get nodes` and `kubectl -n kube-node-lease get leases`.

The worker verifies the name `kube32-apiserver` against the installed certificate even after a DHCP change. Once the board knows UTC it also checks validity dates. Registration, heartbeats, Pod sync, service lookup, the worker's connection to the egress gateway and API requests forwarded over USB use this trust setting. A failed handshake sends no API request and never retries in plain HTTP.

If the control board loses its key or you replace it, fetch the new certificate over USB into a new file and repeat the install on every worker. The worker stays disconnected until it can verify the server. To return a worker to HTTP, first clear the token with `K32_CMD:TOKEN:off`, then send `K32_CMD:APICA:off` after reboot.

For a host worker, use the same PEM. The example expects `KUBE32_API_TOKEN` in the worker environment when authentication is enabled.

```sh
kube32-sim --role worker --node-name lab-worker --node-id 7 \
  --join https://192.168.4.1:6443 --api-ca kube32-ca.pem
```

With an explicit HTTPS URL and no `--api-ca`, the worker validates the original host name or IP against the system trust store. Automatic HTTPS discovery requires `--api-ca`. The Wasm egress CA setting is independent.

### Connections back to the worker

A worker configured for HTTPS generates a separate P-256 serving key at boot. The key stays in RAM. Registration publishes its public PEM certificate in `metadata.annotations["kube32.io/kubelet-ca"]` together with the kubelet address and port. The control plane verifies `kube32-kubelet` against that certificate for storage, blobs, peripheral management and checkpoints. A reboot replaces the certificate, including when the Node name and UID stay the same. Direct plain HTTP requests to these management endpoints receive `403`.

On a cluster with administrator authentication, the control plane refuses to send its token to a remote kubelet without a usable certificate. Local connections to `127.0.0.1` can still use HTTP. Before upgrading an authenticated fleet, install the new worker firmware and its API trust anchor on each worker. Then upgrade the control plane. Older remote workers can still send heartbeats, but a new authenticated control plane cannot proxy files or migrate Pods through them until they publish a certificate.

If the node proxy returns `503` for a missing certificate, check `api_tls=on` and wait for the worker to register. A `502` during the TLS handshake can indicate a stale certificate or an address that now belongs to another board. Verify the worker identity and connectivity before retrying. Never copy the administrator token to a test HTTP endpoint.

## Configuring kubeconfig for TLS and token auth

Configure `kubectl` to verify the certificate and present the bearer token. Including `--tls-server-name=kube32-apiserver` ensures verification succeeds even if the board's IP address changes after the certificate was generated:

```sh
kubectl config set-cluster kube32 \
  --server=https://<control-plane-ip>:6443 \
  --tls-server-name=kube32-apiserver \
  --certificate-authority=<pem file> \
  --embed-certs
kubectl config set-credentials kube32 --token=<token>
kubectl config set-context kube32 --cluster=kube32 --user=kube32
kubectl config use-context kube32
```

Check `K32_CMD:STATUS` on the serial console to verify that `auth=token` and `tls=on` are active. Pin the certificate before sending credentials.

## Namespace access for an operator

An administrator can grant a ServiceAccount read access to workloads and logs in one namespace. The [example Role](https://github.com/arterialist/kube32/blob/main/examples/namespace-observer.yaml) also grants Pod metrics and core Events. The account cannot read Secrets or scale a Deployment. Check that logs and Pod specifications are safe for the reader.

Start with the verified `kube32` context above and the board certificate in `kube32-ca.pem`. The control plane needs UTC to issue tokens. Check `K32_CMD:TIME` on the serial console. On an offline board with an unset clock, send `K32_CMD:TIME:<current RFC3339 UTC timestamp>` once after boot.

```sh
kubectl --context kube32 create namespace plant
kubectl --context kube32 -n plant apply -f examples/namespace-observer.yaml

umask 077
dir=$(mktemp -d)
cp kube32-ca.pem "$dir/ca.pem"
kubectl --context kube32 -n plant create token board-observer --duration=15m > "$dir/token"
server=$(kubectl config view --context kube32 --minify -o jsonpath='{.clusters[0].cluster.server}')
cat > "$dir/config" <<EOF
apiVersion: v1
kind: Config
clusters:
- name: board
  cluster:
    server: "$server"
    tls-server-name: kube32-apiserver
    certificate-authority: ca.pem
users:
- name: observer
  user:
    tokenFile: token
contexts:
- name: plant
  context:
    cluster: board
    user: observer
    namespace: plant
current-context: plant
EOF
kubectl --kubeconfig "$dir/config" auth whoami
kubectl --kubeconfig "$dir/config" auth can-i list pods
kubectl --kubeconfig "$dir/config" get deployments,replicasets,pods
kubectl --kubeconfig "$dir/config" auth can-i get secrets  # no, exit code 1
```

Keep the three files together in a private directory. Relative paths in the kubeconfig resolve next to that file. To end the grant and then revoke the account's tokens, use the administrator context.

```sh
kubectl --context kube32 -n plant delete rolebinding board-observer
kubectl --context kube32 -n plant delete serviceaccount board-observer
kubectl --context kube32 -n plant delete role board-observer
```

### What the control plane checks

- Only the administrator can issue tokens and change ServiceAccounts, Roles or RoleBindings. A RoleBinding grants a Role in its own namespace. A ServiceAccount subject defaults to that namespace. Set `subjects[].namespace` explicitly to grant access to an account from another namespace.
- Rules use `apiGroups`, `resources`, `verbs` and optional `resourceNames`. A rule for `pods` alone excludes `pods/log`. Name-restricted lists and watches need an exact `metadata.name` field selector. A name restriction cannot grant top-level create. Avoid wildcards. Anyone who can write workload templates may be able to run code that reads Secrets or uses devices in that namespace.
- Requests for all namespaces, cluster resources, node proxies, firmware, snapshot transfers and `/metrics` require the administrator. ServiceAccounts can read API discovery and check their own access. Use `kubectl auth can-i` for a specific operation. A wildcard in `--list` still has the restrictions above.
- Tokens require HTTPS. They are opaque credentials for this control plane. Omit the audience or supply `https://kube32-apiserver`. The default lifetime is one hour and the maximum is 24 hours. The control plane holds at most 32 active token digests in RAM. Requesting another while all slots are occupied returns `429`. Rebooting invalidates every issued token. Roles, bindings and accounts survive a reboot with persistent storage.
- A token follows the account UID. Deleting and recreating the same account cannot restore an old token. Optionally bind a credential to a Pod or Secret in the account namespace using `kubectl create token ... --bound-object-kind=Secret --bound-object-name=session`. Deleting that object revokes the token too.
- Changing a Role or RoleBinding closes delegated watches and following log streams so clients can reconnect with current permissions. Deleting a RoleBinding removes that grant. Other bindings can still grant access.

## Using k9s

`k9s` reads the active context from `KUBECONFIG` or `~/.kube/config` and uses the same cluster URL, TLS settings, and bearer token:

```sh
k9s --context kube32
```

Use `KUBECONFIG="$dir/config" k9s --context plant -n plant` for the example account. Cluster views require the administrator.

## Limitations

- Workers without a configured certificate still default to plain HTTP. Enabling TLS on the control board alone leaves these workers unchanged.
- Ingress, application requests to Pods, IPC and discovery still need a trusted network. Authentication protects Node registration. Anyone with administrator access can replace a Node's serving certificate.
- The board administrator credential is shared across workers. ServiceAccount permissions apply to the Kubernetes API only.
- The supported subset excludes ClusterRoles, ClusterRoleBindings, user and group subjects, impersonation, automatic token mounts, external JWT validation and token attestations. Policies have no effect when authentication is disabled.
