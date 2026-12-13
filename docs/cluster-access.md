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

Use one administrator token on the control plane. Give each worker its [own credential](#enroll-a-worker) and use [ServiceAccounts](#namespace-access-for-an-operator) for operators who need access to a namespace.

On a trusted workstation, generate the administrator token once in a new private directory. Keep the file outside source control. The example uses a POSIX shell and OpenSSL.

```sh
umask 077
mkdir -p "$HOME/.kube/kube32-lab"
cd "$HOME/.kube/kube32-lab" || exit 1
test ! -e admin.token && openssl rand -hex 32 > admin.token
kube32 console --port /dev/ttyACM0 --export-ca kube32-ca.pem
kube32 console --port /dev/ttyACM0 --admin-token-file admin.token
```

The last command checks the board's role and TLS setting, writes the token to the `k32` NVS namespace over USB and reboots the control board. [Configure kubectl](#configuring-kubeconfig-for-tls-and-token-auth) with these files. Keep the administrator token private. Anyone with it can administer the cluster.

For an existing fleet, upgrade the worker firmware and [install the control board certificate](#worker-https) on each worker first. Upgrade the control plane, enroll the workers individually, then replace the old shared administrator token on the control plane and update the administrator's kubeconfig. Rotate any credential previously used over HTTP. A worker with the old shared token has full administrator access for as long as that token remains valid.

The manual serial command `K32_CMD:TOKEN:<token>` accepts 16 to 128 printable ASCII characters without spaces. `K32_CMD:TOKEN:off` clears the credential and reboots. Clearing it on the control plane gives **every API client administrative access**. Do this only on an isolated development network.

If the board cannot open its settings or read a configured credential, it stops startup and reports the error on the serial console. Check the flash layout and NVS before resetting anything. Erasing NVS loses the token, private key and certificate. An absent token starts the API with authentication disabled.

On the host simulator use `kube32-sim --tls --token-file admin.token`. A token file accepts a single token with an optional final newline and takes precedence over `KUBE32_API_TOKEN`. The legacy `--token` option puts the token in the process arguments.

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

Use a trusted USB connection to transfer the control board's **public** certificate. Replace the device names with your serial ports. Close any console or gateway already using the port. If you already exported `kube32-ca.pem` during administrator setup, skip the export command.

```sh
kube32 console --port /dev/ttyACM0 --export-ca kube32-ca.pem
kube32 console --port /dev/ttyACM1 --api-ca kube32-ca.pem
```

1. The first command reads `K32_CMD:CERT` on the control plane. It writes a new PEM file and prints its SHA-256 fingerprint.
2. Run the second command on each worker. Compare the printed fingerprint with the one from the control plane. The worker validates the certificate, stores it under `api_ca` in NVS and reboots.
3. Open `kube32 console --port /dev/ttyACM1`. Send `K32_CMD:STATUS` and check for `role=worker` and `api_tls=on`. The separate `tls` field describes the local API server. A worker can show `tls=off` even when it connects over HTTPS.
4. Note the `node` name. Close the console and [enroll this worker](#enroll-a-worker) using the authenticated control plane.

The worker verifies the name `kube32-apiserver` against the installed certificate even after a DHCP change. Once the board knows UTC it also checks validity dates. Registration, heartbeats, Pod sync, service lookup, the worker's connection to the egress gateway and API requests forwarded over USB use this trust setting. A failed handshake sends no API request and never retries in plain HTTP.

If the control board loses its key or you replace it, fetch the new certificate over USB into a new file and repeat the install on every worker. The worker stays disconnected until it can verify the server. To return a worker to HTTP, first clear the token with `K32_CMD:TOKEN:off`, then send `K32_CMD:APICA:off` after reboot.

### Enroll a worker

Use the [administrator context](#configuring-kubeconfig-for-tls-and-token-auth) on the workstation. Replace `lab-worker` with the exact Node name from `K32_CMD:STATUS`. Only use a USB device you trust.

```sh
kube32 worker enroll lab-worker --port /dev/ttyACM1 --context kube32
kubectl get workercredentials
kubectl get node lab-worker
kubectl -n kube-node-lease get lease lab-worker
```

The CLI checks the board's role, name, HTTPS setting and installed public certificate against the selected cluster before issuing a token. It sends the credential over USB without printing it, then waits up to 90 seconds for the new registration and `Ready=True`. Use `--no-wait` to provision a disconnected worker. After reboot, `K32_CMD:STATUS` shows `worker_auth=scoped` and `api_tls=on`. A board without the certificate fingerprint field needs the new firmware.

For a Linux or simulator worker, save the token to a **new** private file and transfer it and the public PEM securely to the worker. Keep `admin.token` on the administrator's workstation.

```sh
kube32 worker enroll lab-worker --output lab-worker.token --context kube32
kube32-sim --role worker --node-name lab-worker --node-id 7 \
  --join https://192.168.4.1:6443 --api-ca kube32-ca.pem --token-file lab-worker.token
```

With an explicit HTTPS URL and no `--api-ca`, the worker validates the original host name or IP against the system trust store. Automatic HTTPS discovery requires `--api-ca`. The Wasm egress CA setting is independent.

### Rotation and revocation

To replace a credential, run `kube32 worker enroll lab-worker --port /dev/ttyACM1 --rotate`. For a file, supply `--rotate --output lab-worker-next.token` and restart the worker with the new file. The server invalidates the old credential when it accepts the rotation. If delivery fails, check `kubectl get workercredentials` and repeat with `--rotate`. A timeout after the board confirms storage can instead mean a network or API address problem.

To revoke access, run `kubectl delete workercredential lab-worker`. New API requests from that worker fail authentication. The control plane stops opening management connections to the previous registration. Deleting a Node alone does **not** revoke its credential. For a planned retirement, drain the worker first, then revoke its credential, clear its token over USB and delete the Node. A disconnected board may keep running its Pods and retain data it already received. Revocation cannot wipe the board or terminate an in-flight transfer.

The worker stores its token in NVS. The control plane stores a SHA-256 verifier and public identity in its object store. A journal-backed store preserves enrollments and revocations across reboot. Protect physical flash and backups. Worker credentials have no automatic expiry. Changing the administrator token leaves these enrollments in place.

### What a worker can do

- Register its own Node, report hardware inventory, renew its Lease and send status, Events, logs and metrics for its assignments. Cordon, taints, operator labels and firmware targets remain operator controlled. A worker can report inaccurate hardware and status information. Use operator-owned labels for trusted placement.
- Read Pods assigned to that Node, the Secrets and ConfigMaps they reference through `env` or `envFrom`, their referenced Wasm images and restore data. A Secret reference permits reading the whole Secret. Separate unrelated values into different Secrets.
- Look up Services, Endpoints, NetworkPolicies, namespace labels and peer Pod labels and ports for routing. A Pod with `SERVICE_CALL` can use the HTTPS gateway and wake on-demand Devices in its own namespace. A worker cannot list Secrets, create workloads, change RBAC or proxy another Node.
- Retrieve firmware matching its assigned digest. Firmware uploads, rollout selection and deletion require administrator access.

### Connections back to the worker

A worker configured for HTTPS generates a separate P-256 serving key at boot. The key stays in RAM. Registration publishes its public PEM certificate in `metadata.annotations["kube32.io/kubelet-ca"]` together with the kubelet address and port. The control plane verifies `kube32-kubelet` against that certificate for storage, blobs, peripheral management and checkpoints. A reboot replaces the certificate, including when the Node name and UID stay the same. Direct plain HTTP requests to these management endpoints receive `403`.

The control plane binds the `kube32.io/worker-credential` Node annotation to the credential UID and revision at registration. It uses a separate callback token derived from the verifier and the current serving certificate. The API rejects this callback token as a worker credential. Rotation or re-enrollment requires a fresh registration before file transfers and migrations can resume.

Legacy workers still use the shared token until enrollment. An authenticated control plane refuses to send it to a remote kubelet without a usable certificate. Local connections to `127.0.0.1` can still use HTTP.

If the node proxy returns `503` for a missing certificate, check `api_tls=on` and wait for the worker to register. A `502` during the TLS handshake can indicate a stale certificate or an address that now belongs to another board. Verify the worker identity and connectivity before retrying. Never copy the administrator token to a test HTTP endpoint.

## Configuring kubeconfig for TLS and token auth

Use the directory containing the exported certificate and administrator token. Set the server address to your control plane. The certificate name stays fixed when DHCP changes its address.

```sh
cd "$HOME/.kube/kube32-lab"
kubectl config set-cluster kube32 \
  --server=https://192.168.4.1:6443 \
  --tls-server-name=kube32-apiserver \
  --certificate-authority=kube32-ca.pem \
  --embed-certs
kubectl config set users.kube32-admin.tokenFile "$PWD/admin.token"
kubectl config set-context kube32 --cluster=kube32 --user=kube32-admin
kubectl config use-context kube32
kubectl get nodes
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
- Legacy workers using the administrator token have unrestricted API access. ServiceAccount permissions apply to the Kubernetes API only.
- The supported subset excludes ClusterRoles, ClusterRoleBindings, user and group subjects, impersonation, automatic token mounts, external JWT validation and token attestations. Policies have no effect when authentication is disabled.
