# mvGP Command Center

| [README](../README.md) | **Command Center** | [Worker](../worker/README.md) | [mvHH (Hints Hub)](../docs/mvhh/README.md) | [mvXGBoost](../docs/mvxgboost/README.md) | [mvOrchestrate](../docs/mvorchestrate/README.md) |
| :---: | :---: | :---: | :---: | :---: | :---: |

The mvGP Command Center is a self-hosted coordinator for algorithmic trading research with distributed backtesting. Define the strategy evaluation policy and market history once, then publish the same experiment to all registered workers. The center serves the pinned inputs, relays peer hints through mvHH, and collects progress reports, rule counts, and approved strategies. The workers run genetic search, train their local mvXGBoost models, and backtest candidate rules on historical market data. [Worker search and simulation](../worker/README.md) · [mvXGBoost model and scoring](../docs/mvxgboost/README.md)

[Install](#install-the-command-center) · [Activate an experiment](#activate-an-experiment) · [Configuration reference](#configuration-reference) · [Protocol](#protocol-and-recording) · [Reports](#operate-and-export) · [Backups](#back-up-the-center) · [Troubleshooting](#troubleshoot)

## What runs on the center

```mermaid
flowchart LR
    O["Operator prepares a contract and market archives"]
    W["Registered workers"]
    subgraph C["Command Center"]
        A["Active release and market files"]
        P["Authenticated RPC · TCP 8667"]
        H["mvHH relay · TCP 8666"]
        S[("Worker reports, counters, and strategy archive")]
        D[("Hints, receipts, and development evidence")]
    end
    O -->|Installer activates the release| A
    A -->|Active contract and pinned archives| P
    P -->|Signed contract and market chunks| W
    W -->|Telemetry, counters, and results| P
    P --> S
    W <-->|Offers, acknowledgements, and feedback| H
    H --> D
    classDef release fill:#fff2d9,stroke:#a1671b,color:#503505
    classDef center fill:#e4f5ed,stroke:#2e765d,color:#173f32
    classDef worker fill:#eaf2ff,stroke:#3d6497,color:#183650
    class O,A release
    class P,H,S,D center
    class W worker
```

The `mvgp-center` process serves both listeners on the configured IPv4 address. One deployment can register up to four workers. Workers initiate both TCP connections, so the center needs no inbound connection to any worker. Both roles can run on the same host under their separate service accounts and state directories. [Center process](center.c) · [Center systemd unit](../install/mvgp-center.service) · [Worker setup](../worker/README.md)

## Install the command center

Use a 64-bit Linux host with systemd, local persistent storage, and a private IPv4 address reachable by the workers. Keep host clocks synchronized and permit worker traffic to TCP `8667` and `8666`. The native protocols authenticate messages and protect their integrity. Use a VPN when traffic crosses an untrusted network.

On Debian or Ubuntu, install the build and installation dependencies. Run the remaining commands from the mvGP checkout on the center host.

```sh
sudo apt-get update
sudo apt-get install build-essential git openssl pkg-config libevent-dev libjson-c-dev libssl-dev libsqlite3-dev zlib1g-dev
git clone https://github.com/Investments-RO/mvgp.git
cd mvgp
make -C install
```

### 1. Place the prepared input bundle on the host

Prepare the experiment with a reusable JSON backtesting policy, M1 execution bars, and H1 signal bars. The policy records choices such as development and holdout periods, trading costs, risk settings, and strategy qualification rules. The preparation tool writes `contract.json` and binary archives named by their complete SHA-256 digests. Place the entire output directory on the command center so each worker can load the same policy and exact market history. [Prepare market data and policy](../README.md#1-export-market-history) · [Input preparation tool](../tools/mvgp-prepare.c)

The binary archive pinned by `.source.file_sha256` supplies M1 execution bars. The archive pinned by `.contract.final_validation.hourly_sha256` supplies the signal data. The center installation uses the contract's digest names and validates the archive contents before activation. Keep the original prepared directory so you can reproduce or reactivate the experiment.

### 2. Register worker credentials

Choose a distinct ID from `1` to `4` for each worker. Generate one token per ID. A token is a file containing 64 lowercase hexadecimal characters with an optional final newline. Transfer the matching token privately to each worker operator and record which ID it belongs to. The center configuration stores token paths.

```sh
install -d -m 0700 "$HOME/mvgp-keys"
(umask 077 && openssl rand -hex 32 > "$HOME/mvgp-keys/worker-1.token")
```

### 3. Install and start the service

Replace `CENTER_LISTEN_IPV4` with an IPv4 address assigned to the center host and reachable from the workers. Add an ID and token-file pair for each additional worker in the same command.

```sh
sudo ./install/mvgp-install center /path/to/inputs 'CENTER_LISTEN_IPV4' 1 "$HOME/mvgp-keys/worker-1.token"
sudo systemctl status mvgp-center.service
sudo journalctl -u mvgp-center.service -n 30 --no-pager
```

The installer builds the native service and stages the binary, contract, market files, configuration, and private token copies under `/opt/mvgp/center/`. It uses the dedicated `mvgp-center` system account and verifies the market archives and initializes the SQLite stores with `mvgp-center prepare`. It selects the staged release through `/opt/mvgp/center/current` and enables the systemd service. Look for the journal message reporting both RPC and mvHH listeners ready before installing workers. [Installer](../install/mvgp-install.c) · [Center startup](center.c)

Give each worker operator the center IPv4 address, the registered numeric ID, and that ID's own token. A worker supervisor fetches the active contract before starting its native search. [Install and run a worker](../worker/README.md)

## Activate an experiment

Build a fresh input bundle when changing market history, backtest date ranges, or the evaluation policy. To study a change in one of those inputs, preserve the outgoing bundle and export its counters and approved strategies before activating the next experiment. Put the new prepared directory on the center host and run the short installer form from the checkout.

```sh
sudo ./install/mvgp-install center /path/to/new-inputs
```

This command reads the IPv4 address, listener ports, and worker registrations from the installed configuration, copies the registered tokens into the staged release, and reuses the persistent SQLite directory. It prepares and verifies the new bundle before stopping the current service. The service reads the new configuration at startup. If systemd reports that activation failed, the installer restores the previous release link when a previous installation exists. Use the journal to confirm the new process opened both listeners. [Release staging and activation](../install/mvgp-install.c)

Workers keep their installed software, IDs, tokens, and compute settings. During normal search, each supervisor checks for the active contract at intervals of about 30 seconds. It uses the received generation and manifest digest to identify the run, stages the archives, and confirms the active contract again after transfer. Only then does it gracefully stop the earlier search and start the new run. If the center changes while an archive is being fetched, the worker retries from the new active contract. Transfer and shutdown time can extend the switch beyond a single poll. [Worker supervisor](../worker/native/mvgp-supervisor.c)

An activation restarts the mvHH listener and re-establishes worker sessions against the new routing scope. A previously stored offer stays in its original scope. Use `status` to confirm each worker has started sending fresh reports for the activated generation before comparing its activity with peers. [Relay scope authorization](mgen-hints-main.c) · [Worker reports](#read-the-reports)

To reactivate a previous experiment, run the short installer form with its saved input bundle. Workers can resume that exact run when its generation and manifest still match their local state. Rebuilding an input bundle from the same policy and prices assigns a new generation.

### Change the worker roster or software revision

Use the full center installation form with the complete intended ID/token roster when changing the listen address, adding or removing a registration, or rotating a token. The full form sets the standard ports. Install the corresponding identity and new token on every worker whose credentials changed. Coordinate a center address change with all worker operators.

For a software upgrade, build the installer with `make -C install` from the intended revision on the center and worker hosts. Install the center using the desired prepared bundle. Then run each worker's installer with its existing registration and desired compute settings. A later data or policy update can again use the short center command. [Installer arguments and behavior](../install/mvgp-install.c) · [Worker installation](../worker/README.md)

## Configuration reference

The installed service reads `/opt/mvgp/center/current/config.json`. The installer writes the JSON and files together in a release directory. Use the installer to update a managed service. The binary also accepts the path to a configuration file as a command argument. [Configuration reader](center-config.c)

| Key | Type | Meaning |
| --- | --- | --- |
| `listen` | IPv4 string | Local address used by both listeners. |
| `rpc_port` | Integer | Native contract, archive, telemetry, and publication TCP port. Defaults to `8667`. |
| `hints_port` | Integer | Authenticated mvHH TCP port. Defaults to `8666` and must differ from `rpc_port`. |
| `contract` | Absolute file path | Active experiment bundle, usually the release's `contract.json`. |
| `market_dir` | Absolute directory path | Market archives named `<sha256>.bin`. |
| `state_dir` | Absolute directory path | Existing writable directory for the center and relay SQLite stores. |
| `workers` | Object | Maps each registered worker ID string to the absolute path of its private token file. At least one registration is required. |

The configuration, contract, archives, and tokens must be readable by the center account. The token files must be regular files, each with a distinct value. For an installer-managed service, token files in the release have mode `0640` and access through the service group. The standard worker installer configures the standard center ports. Any deployment-specific port changes must also appear in the corresponding worker configurations.

### Identity and scope

| Contract field | Use on the command center |
| --- | --- |
| `.contract.generation` | Identifies the active generation for reports, experiment operations, and published results. |
| `.contract.experiment_manifest.manifest_digest` | Identifies the pinned manifest for counter streams, archived strategy admission, history-access receipts, and mvHH routing. |
| `.contract.experiment_manifest.evaluation_context_id` | Pins the evaluator context used by strategy proof checks and mvHH session authorization. |
| `.contract.profile.policy_digest` | Identifies the policy in strategy validation and relay negotiation. |
| `.source.file_sha256` and `.source.bytes` | Pin the M1 archive and its file size. |
| `.contract.final_validation.hourly_sha256` | Pins the archive that supplies the signals. |

The server keeps the active bundle in memory for the lifetime of the process. The market listener only serves the digests pinned to that bundle. Generate the contract and archives together and switch them using the installer. [Contract loader and market file selection](center-config.c) · [Active RPC dispatch](center.c)

## Protocol and recording

The RPC listener receives binary frames over TCP. It authenticates requests with HMAC-SHA-256 under the worker's key, checks that timestamps are within 60 seconds of the center clock, and rejects replayed nonces. The response is authenticated and binds to the request nonce. Archive requests address a digest and an offset. Workers check the SHA-256 of the complete downloaded file before it enters their local cache. [RPC frame format](../worker/native/mgen-archive-wire.h) · [Client verification](../worker/native/mgen-rpc-client.h) · [Market fetch](../worker/native/mvgp-fetch.c)

| RPC operation | Role in an experiment |
| --- | --- |
| Contract fetch | Returns the active bundle to an authenticated supervisor. The response omits the center's local market-source path. |
| Market fetch | Retrieves a binary chunk by active archive digest and offset. |
| Worker status | Stores the latest valid snapshot for the authenticated worker. The center checks the worker ID, generation, and capture time. |
| Search counters | Registers a run and stream for the active manifest and records ordered counter batches. A retry for an already accepted sequence must match its stored digest. |
| History exposure | Records the embedded evaluator's declared holdout access when its interval and role match the manifest. |
| Execution archive | Authenticates the submitting worker, validates the strategy's active scope, market, and executable and work identities, then stores the submission. |
| Publication | Confirms the archived strategy for the same authenticated worker and work reference. Confirmed strategies appear in the `results` export. |

The worker sends approved strategies through the archive and publication operations. A publication can arrive before its archive event. The center asks the worker to retry until it can match the persisted attempt. Repeated identical archive submissions are accepted without creating another attempt. The center checks event identity and provenance. The final historical pass itself is produced by the worker's embedded evaluator. [Storage, validation, and publication](center-store.c)

### mvHH listener

The Hints Hub uses TCP `8666` and its own authenticated session protocol. It checks an authenticated worker's active contract, including generation, policy, archives, and evaluation context. It derives a routing scope from the current manifest and development inputs. Offers and outcomes stay bound to that scope, so workers joining a newly activated manifest exchange matching evidence. [Relay authorization](mgen-hints-main.c) · [Hints Hub operation and evidence checks](../docs/mvhh/README.md)

## Operate and export

Run these commands on the command center host. The systemd journal records startup, port binding, and service errors.

```sh
sudo systemctl status mvgp-center.service
sudo journalctl -u mvgp-center.service -f
```

The active contract contains identifiers for the generation, manifest, evaluation context, and both archives.

```sh
sudo cat /opt/mvgp/center/current/contract.json
```

### Read the reports

Use the center reports to verify that workers are running the same experiment, track how often candidates reach or pass evaluation rules, and export the strategies that completed publication. The commands emit one JSON object per line to standard output and select the experiment from the supplied configuration. Run them with the center service account so they can read the installed configuration and SQLite state.

```sh
sudo -u mvgp-center /opt/mvgp/center/current/mvgp-center status /opt/mvgp/center/current/config.json
sudo -u mvgp-center /opt/mvgp/center/current/mvgp-center counters /opt/mvgp/center/current/config.json
sudo -u mvgp-center /opt/mvgp/center/current/mvgp-center results /opt/mvgp/center/current/config.json
```

| View | Selection and interpretation |
| --- | --- |
| `status` | Latest stored report per worker for the selected generation. Read `worker_instance`, `generation`, and `captured_at` together. `received_at` is the center's Unix timestamp for receipt. A saved snapshot describes activity at capture time. |
| `counters` | Cumulative rule-event counts keyed by `worker_id` and `rule`, scoped to the selected generation and manifest. Compare samples using the same manifest, reporting interval, and rule. |
| `results` | First published record for each distinct strategy identity in the selected generation. Records contain the retained executable, work and evidence identifiers, and fields sent by the evaluator. An empty export can mean no qualifying strategy has completed publication. |

Save the contract, Git revision, and observation interval alongside the exported reports. When comparing backtesting runs, match the reporting interval and account for differences in the policy and market data. Use worker status for search progress, counters for rule events, and the results export for distinct published strategies. [Queries, telemetry replacement, and counter transactions](center-store.c)

### Stop and start the service

```sh
sudo systemctl stop mvgp-center.service
sudo systemctl start mvgp-center.service
```

During center downtime, a running worker can continue local search under its loaded contract. Contract refreshes, result delivery, and peer exchange require the center. A worker starting cold waits for an authenticated active contract. After a restart, use the logs and timestamps to confirm traffic has resumed.

## Back up the center

| Location | Contents |
| --- | --- |
| `/opt/mvgp/center/current/` | Symlinked view of the active binary, contract, market directory, configuration, and token files. |
| `/opt/mvgp/center/release.*/` | Individual staged and activated releases. Each contains its own immutable market copies and credentials. |
| `/var/lib/mvgp-center/center.sqlite3` | Worker snapshots, history-access records, counter streams and totals, and retained strategies. |
| `/var/lib/mvgp-center/archive.sqlite` | mvHH offers, deliveries, feedback, and relay state. |
| `/var/lib/mvgp-center/research.sqlite` | Attached mvHH evidence store. |
| `/var/lib/mvgp-center/mvgp-admission.sqlite` | Relay admission state. |
| `/var/lib/mvgp-center/live-development.sqlite` | Short-lived operational development evidence. |

For a coordinated backup, stop the center and copy the full state directory, including any SQLite journal or WAL files that remain. Save the active release or the original input bundle, the installation revision, and the worker roster. Preserve tokens in restricted backup storage. Start the service again after the snapshot. A live backup must keep a consistent view of each SQLite store and its journals. A file copy of just one open database omits related relay or WAL state. [SQLite stores used by the center](center-store.c) · [Relay stores and retention](mgen-hints-archive.c)

To restore on another host, preserve the state directory and its service-account access. Install the matching revision with the saved input bundle and worker tokens, using the address reachable on the restored host. Preserve any previous release directories referenced by a saved configuration or regenerate the configuration using the installer. Verify the active generation and incoming reports after startup.

Account for retained release directories as well as database files when planning disk space. A center activation stages a copy of its candidate archives before switching the service and leaves the preceding release available. The runtime SQLite directory is independent of the active release.

## Troubleshoot

| Observation | What to check |
| --- | --- |
| Initial preparation fails | Verify that the bundle contains the contract and both exact digest-named archives. Check file permissions, free space in `/opt/mvgp/center` and `/var/lib/mvgp-center`, and write access to the state directory. |
| Center exits during startup | Read its systemd journal. Check that the configured IPv4 address is assigned, both ports are available, service files are readable, and `prepare` initialized the SQLite stores. |
| Worker cannot fetch a contract | Check the configured IPv4 address and access to TCP `8667`, clock synchronization, and the correspondence between registered ID and token. See the supervisor journal on that host. |
| Contract fetch succeeds but archive fetch retries | Check the journal on the worker and confirm both digest files exist in the active center release. A change of contract during a transfer can invalidate the requested digest. The supervisor asks for the active contract again. |
| Worker status is absent or old after activation | Compare the center's active generation and manifest with the supervisor's startup message. Allow time for archive authentication, transfer, and graceful shutdown of the previous search. A stale snapshot can outlive its process. |
| Search runs without peer offers | Confirm access to TCP `8666`, compatible live workers in the active scope, and eligible donor and receiver work. A relay connection alone does not create compatible evidence. |
| The results export is empty | Check that workers reached final evaluation, reported approved strategies, and completed archive delivery and publication. The `counters` view distinguishes progress through different rules. |
| A short activation cannot read a registration | Confirm `/opt/mvgp/center/current/config.json` and the referenced token files are intact. To reconstruct missing registration files, use the full installer form with the intended roster and saved tokens. |

### Source map

- [Native server, market chunks, and command entry point](center.c)
- [Configuration, credentials, and active archive paths](center-config.c)
- [SQLite schema, counter receipts, and publication checks](center-store.c)
- [mvHH transport and scope binding](mgen-hints-main.c)
- [mvHH session and delivery logic](mgen-hints-core.c)
- [Installation and activation](../install/mvgp-install.c)
- [Worker supervision and experiment transitions](../worker/native/mvgp-supervisor.c)
