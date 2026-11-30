# mvGP Worker

| [README](../README.md) | [Command Center](../center/README.md) | **Worker** | [mvHH (Hints Hub)](../docs/mvhh/README.md) | [mvXGBoost](../docs/mvxgboost/README.md) | [mvOrchestrate](../docs/mvorchestrate/README.md) |
| :---: | :---: | :---: | :---: | :---: | :---: |

Run automated trading strategy generation and historical backtesting on Linux. The mvGP worker uses genetic programming to evolve executable entry and exit rules, learns which edits are promising from development simulations, and evaluates eligible strategies against a final policy. The command center supplies the experiment contract and prepared market history, which can come from MetaTrader 5 (MT5) exports. Each worker keeps its own population, learning checkpoints, caches, and pending results.

[Provision a host](#provision-a-worker) · [Follow an experiment](#follow-the-active-experiment) · [Understand the native engine](#native-search-and-evaluation) · [Inspect state](#installed-files-and-persistent-state) · [Troubleshoot](#troubleshoot)

## Provision a worker

The installer runs on a 64-bit little-endian Linux host with systemd. Install the command center and register a worker ID before provisioning the host. Keep the application revisions compatible across both roles. The center can share the machine with a worker when both services have sufficient resources. Each host runs one installed worker service with its own ID and token. [Command center setup](../center/README.md) · [Market history and policy preparation](../README.md#2-prepare-an-experiment)

1. Obtain the center's reachable private IPv4 address, the registered worker ID from `1` through `4`, and the token assigned to that ID. Transfer the token in a private file. The file contains one 64-character lowercase hexadecimal value.
2. Allow outbound TCP from the worker to the center's RPC and Hints Hub listeners. The standard installer uses `8667` for contracts, archives, counters, and results, and `8666` for peer hints. Keep both hosts' system clocks synchronized because the RPC checks request timestamps. Use a trusted private network or VPN for the authenticated TCP traffic.
3. Install the native toolchain and libraries and build the installer. Substitute the real center address, worker ID, and securely transferred token path.

```sh
sudo apt-get update
sudo apt-get install build-essential git libjson-c-dev libssl-dev zlib1g-dev
git clone https://github.com/Investments-RO/mvgp.git
cd mvgp
make -C install
sudo ./install/mvgp-install worker 'CENTER_IPV4' 1 /path/to/worker-1.token
```

The installer builds native executables for the host, creates the dedicated `mvgp-worker` account, stages a release, and starts `mvgp-worker.service`. The supervisor in that service connects to the center and prepares the experiment. Look for `Starting the native worker for ...` in the journal and then the native generation line with CPU and market row counts. The command center's status view can confirm that reports are arriving for the expected ID and generation. [Installer](../install/mvgp-install.c) · [Worker service](../install/mvgp-worker.service)

```sh
sudo systemctl status mvgp-worker.service
sudo journalctl -u mvgp-worker.service -f
```

### CPU budget

Add a compute percentage from `1` to `100` after the token path. The default is `100`. Below `100`, the installer calculates the systemd quota as the host's online logical processor count multiplied by the supplied percentage. Systemd expresses its quota relative to one logical CPU. A setting of `100` leaves the unit without this installer-set quota. The quota covers the service's native search and simulation threads together.

```sh
sudo ./install/mvgp-install worker 'CENTER_IPV4' 1 /path/to/worker-1.token 60
```

The native scheduler observes CPU affinity and cgroup limits and sizes work within the capacity it sees. Host limits, shared machine load, and the mix of simulation, learning, and persistence work affect realized throughput. [CPU scheduler](native/mgen2-cpu.c) · [Resource and indicator cache](native/market-cache.c)

### CUDA accelerator

The worker can run search and backtesting on the CPU. To enable optional CUDA acceleration on a compatible NVIDIA GPU, install the NVIDIA driver and a toolkit containing `nvcc`, `cuda.h`, and `nvml.h`. Append `--cuda` as the final argument of the worker installation command. The CPU percentage remains optional.

```sh
sudo ./install/mvgp-install worker 'CENTER_IPV4' 1 /path/to/worker-1.token 60 --cuda
```

The installer places `mvgp-cuda.so` beside the worker executable. The worker attempts to load the module and exposes available accelerator devices and work counters in its metrics. Supported operations include indicator averaging, tree gradient and histogram work, model prediction, and Monte Carlo drawdown calculations. GPU scheduling applies the configured compute percentage to supported accelerator work. The native CPU paths implement the search and evaluation, and the accelerator handles eligible operations when it is available. The installed module and a positive device count are separate observations. [Build targets](Makefile) · [GPU interface](native/mvgp-gpu.c) · [CUDA implementation](native/mvgp-cuda-driver.c)

## Follow the active experiment

The worker installer configures the machine once. An operator activates market or policy changes on the command center using a prepared input bundle. The installed worker discovers the active experiment and follows it. Reinstall the worker to change its software revision, identity, token, or installer-managed compute settings. [Activate an experiment](../center/README.md) · [Worker supervisor](../worker/native/mvgp-supervisor.c)

```mermaid
sequenceDiagram
    participant S as Worker supervisor
    participant C as Command center
    participant D as Local archive and run state
    participant N as Native worker
    S->>C: Request authenticated active contract
    C-->>S: Generation, manifest, and archive digests
    alt Same generation and manifest
        S->>N: Leave current process running
    else Different generation or manifest
        S->>D: Validate any cached archive by SHA-256
        opt Required archive is absent or corrupt
            S->>C: Download archive by digest
            C-->>S: Authenticated archive chunks
            S->>D: Store the archive after SHA-256 verification
        end
        S->>C: Request active contract again
        C-->>S: Current generation, manifest, and archive digests
        alt Confirmation matches
            S->>D: Install confirmed contract in its run directory
            S->>N: Send TERM and wait for exit if running
            S->>N: Start native worker with the confirmed inputs
            N->>C: Register counters and reconnect to peer exchange
        else Inputs changed or could not be prepared
            S->>N: Leave current process running if present
        end
    end
```

### What happens from startup to the first evaluation

1. **Resolve the installed release.** Systemd starts the supervisor using the current release and the persistent state root. The supervisor takes an exclusive lock so only one process stages contracts for that state root.
2. **Read and authenticate the active contract.** The fetch utility authenticates the RPC using the registered token. The supervisor reads the generation, manifest digest, M1 digest, and H1 digest. The generation must agree with the experiment ID in the manifest. The native worker subsequently checks the full contract, rule payload, market identities, and required time windows.
3. **Stage the archives.** The supervisor checks an existing archive's complete SHA-256 before sharing it with a new run. A cache miss or mismatch triggers an authenticated download to a staging file. The fetch utility validates the complete archive before the supervisor moves it into the content-addressed cache.
4. **Reconfirm the intended inputs.** After preparing both market inputs, the supervisor fetches the active contract again. The generation, manifest, and both archive digests must still match. It places the confirmed contract in the generation's run directory before stopping an existing native worker.
5. **Open the native evaluation context.** The new worker takes a run-specific lock, initializes compute resources, loads the contract, and opens the verified market data. It opens the counter stream and initializes its embedded final evaluator. It restores compatible local state, resumes pending reviews, and starts producing new candidates. The hint client joins the exchange for the contract's scope. [Fetcher](native/mvgp-fetch.c) · [Contract and market loader](native/mgen2-market.c) · [Native main and search loop](native/mgen2.c)

### Rollover, interruptions, and restarts

The supervisor waits 30 seconds between attempts. Transfers, archive hashing, and graceful worker shutdown can extend the interval between switches. Workers stage the same centrally published generation independently, so a fleet can briefly report several generations.

An unreachable center or an incomplete transfer leaves a running native worker in place. Local search can continue while it waits for remote services, and operations requiring a center acknowledgment depend on the connection and active scope. A cold start waits for the signed active contract even when the machine already holds archives from a previous run.

On a confirmed switch, the supervisor sends `TERM` to the existing worker, waits for its checkpoint and exit, and starts the confirmed generation in a different state directory. The new generation gets its own state. If the center later activates the exact same generation and manifest, the worker can resume that scope's compatible checkpoints. The archive cache is shared across scopes when the expected byte digest is identical.

Systemd sends the stop signal to the supervisor. It cancels its fetch and asks the native worker to stop. The unit allows the worker's graceful shutdown to finish. If the native child exits unexpectedly, the supervisor reports the failure so systemd can restart it. An operator can stop the service or restart it with the usual systemd commands. [Supervisor lifecycle](native/mvgp-supervisor.c) · [Checkpoint and shutdown logic](native/mgen2.c)

```sh
sudo systemctl stop mvgp-worker.service
sudo systemctl start mvgp-worker.service
sudo systemctl restart mvgp-worker.service
```

## Native search and evaluation

The Linux backtesting engine links strategy search and final historical validation into one native executable. Simulated trades use the account and risk settings from the experiment contract, including spread and commission. This lets the worker evaluate net profit after configured transaction costs. The command center supplies the contract, receives reports and accepted results, and relays peer evidence. [Native source list](Makefile) · [Command center responsibilities](../center/README.md)

| Stage | What happens in the worker | Source |
| --- | --- | --- |
| Candidate construction | The search selects parents, chooses broad, medium, or fine edits, and exports eligible genomes into executable rules. A genome encodes entry and exit logic, direction, filters, and risk controls. | [Search loop](native/mgen2.c) · [Genome and executable construction](native/mgen2-genome.c) · [Search neighborhoods](native/mvgp-search-neighbors.h) |
| Proposal selection | An eligible choice can be ranked by the current learned models. The models use observable parent and edit context and predict criterion-level outcomes and margins. Unscored opportunities and paired challenger results provide reference outcomes. | [Training and promotion](native/mvgp-learning.c) · [Prediction and calibration](native/mvgp-prediction.c) · [mvXGBoost tree booster](../docs/mvxgboost/README.md) |
| Development replay | The simulator uses completed H1 bars for signals and M1 bars to reconstruct order execution from historical prices. The development policy determines which net profit, trade activity, and drawdown criteria are observed or enforced. Compatible cached observations can supply already measured work. | [Replay engine](native/engine.c) · [Development evaluation](native/mgen2-evaluate.c) |
| Final review | The worker evaluates eligible candidates against the pinned final policy inside the same process. The policy can include a reserved historical period, walk-forward testing across development windows, execution stress with higher trading costs, and Monte Carlo drawdown analysis. | [Embedded evaluator](native/executor.c) · [Final rules and reports](native/mgen2-evaluate.c) · [Monte Carlo implementation](native/lab-monte-carlo.c) |
| Reporting and publication | The worker records rule counters, sends periodic status, and stages eligible results in a durable local outbox for authenticated delivery to the center. | [Counter publisher](native/mgen-rule-counters.c) · [RPC transport](native/mgen2-transport.c) · [Publication outbox](native/mgen-execution-archive.c) |

The model receives outcomes that the simulator has actually observed. If an earlier gate blocks work, a later unexecuted check has no recorded result. Numerical margin and pass probability are separate predictions. The evaluator determines whether the executable clears the actual rules.

The worker's Hints Hub client exchanges donor rules and development evidence. Exact reuse requires compatible evidence for the same executable and evaluation context. When a worker varies a donor, it evaluates the resulting child under its own local rules. Eligible results still go through the same final policy. [Hints Hub exchange, compatibility, and diagnostics](../docs/mvhh/README.md)

## Installed files and persistent state

The active software release and the writable search state have separate lifecycles. An installer run activates a release under `/opt/mvgp/worker`. The native worker and its supervisor write their runtime state under `/var/lib/mvgp-worker`.

| Installed location | Purpose |
| --- | --- |
| `/opt/mvgp/worker/current/bin/mvgp` | Native search, tree learning, replay, and final evaluation executable. |
| `/opt/mvgp/worker/current/bin/mvgp-fetch` | Authenticated active contract and market archive fetch utility. |
| `/opt/mvgp/worker/current/bin/mvgp-supervisor` | Supervisor launched by systemd. |
| `/opt/mvgp/worker/current/bin/mvgp-cuda.so` | Optional accelerator built by the CUDA install target. |
| `/opt/mvgp/worker/current/config.json` | Center address, ports, worker ID, token path, and compute setting. |
| `/opt/mvgp/worker/current/worker.token` | The installer-managed private copy of the worker's token. |
| `/opt/mvgp/worker/current/compute.conf` | Active release's systemd CPU settings. |
| `/var/lib/mvgp-worker/market/<sha256>.bin` | Byte-verified local archives keyed by complete SHA-256 digest. |
| `/var/lib/mvgp-worker/<generation>-<manifest>/` | Confirmed contract and state for one experiment scope. |

The generated configuration uses a numeric IPv4 address for `center_host`, integer TCP ports for `center_port` and `hints_port`, a string ID for `worker_id`, an absolute path for `token_file`, and an integer `compute_limit_pct`. The token must be a regular file. The installer makes its copy readable to the dedicated service group and keeps the release under administrator control. The worker also accepts positive byte ceilings using the optional `indicator_cache_max_bytes` and `indicator_cache_snapshot_logical_max_bytes` fields. They apply to memory/cache policy independently of the systemd CPU quota. [Configuration parsing](native/mvgp-worker-config.c) · [Compute and cache options](native/mgen2.c)

### What a run directory preserves

| Artifact inside the run directory | What to look for |
| --- | --- |
| `contract.json` | The signed-response contract confirmed before starting the run. It names both market archives and the evaluation manifest. |
| `<identity>.state` | Population and evolutionary state checkpoint, including the search iteration and random stream state. |
| `proposal-learning-local.bin` | Local model-training checkpoint, scoped to the generation and evaluation context. |
| `evaluation-cache.bin` and `indicator-series.bin` | Snapshots of cached local scores and computed indicator series. The worker checks compatibility on restore and reports save and restore outcomes. |
| `<digest>.verdicts` | Final verdict cache indexed to the applicable search and validation identity. |
| `<identity>/review.pending` | Pending final reviews and their recovery scope. The scoped area also holds holdout parent and reward artifacts when they are produced. |
| `executions/compact-v1/` | Durable queue for compact result records before delivery to the center. |
| `metrics.json` and `generation-cost.jsonl` | Current native operational metrics and append-only process/generation cost observations. |

The worker checkpoints evolution as search advances and attempts to save caches during a graceful stop. Keep the full run directory when preserving resume state. A downloaded archive can be shared across runs with the same byte identity. A model, pending review, or verdict belongs to its validated context. [Persistence and reporting](native/mgen2.c) · [Model checkpoint format](native/mvgp-learning-checkpoint.inc) · [Verdict cache](native/mgen-verdict-cache.c)

## Observe a running worker

Use the systemd service state to determine whether the supervisor is running. Use the journal to follow downloads, contract activation, native startup, and shutdown. The worker's `metrics.json` provides more detail about its current generation. The status, counters, and results collected by the center are separately useful when monitoring multiple hosts. [Center operational views](../center/README.md)

- **Generation and manifest** identify the run you are reading. Check them first during a fleet rollover. An active systemd unit can be in the supervisor's contract-fetch loop.
- **CPU and GPU status** report observed capacity and accelerator activity. A CUDA module can be installed before any eligible operations are dispatched.
- **Cache and persistence** report restore and save progress. The worker can resume evolutionary work while computing missing indicators or evaluations as needed.
- **Search and final counters** separate generated proposals, local passes, fresh final admissions, completed final verdicts, and published results. Several proposals can resolve to the same executable, and already measured outcomes can be reused.
- **Peer outcomes** distinguish received offers, compatible candidates, completed comparisons, and successful reuse. Inspect hint activity together with local search activity. [Hints Hub counters](../docs/mvhh/README.md)

## Troubleshoot

| Observation | Inspect and act |
| --- | --- |
| The service is active and there is no native generation line | Read the journal. Verify the center is running, the numeric IPv4 address and RPC port are reachable, host clocks agree, and the ID and token match the center's registration. |
| A contract arrived but the worker keeps preparing it | Check available space under `/var/lib/mvgp-worker`, the center's active archives, and whether another contract was activated during the transfer. Each archive must match its full SHA-256 digest before the generation can switch. |
| The native process exits soon after startup | Read the first native error. Check contract and rule validation, market boundaries and digests, quota and RAM availability, and creation of the counter stream. Confirm the center still serves that generation. |
| One worker still reports the old generation | Verify the active contract at the center. Follow that worker's journal to identify its poll, archive download, or shutdown step. Compare worker status by generation before aggregating results. |
| GPU work is absent on a CUDA installation | Check that the active release contains `bin/mvgp-cuda.so`, the NVIDIA driver and devices are visible to the service, and native metrics show available accelerator devices. Compare device availability with actual eligible work. |
| Search runs without peer transfers | Verify TCP `8666` separately from RPC. Review experiment scope, donor eligibility, receiver readiness, and Hints Hub counters. |
| Final review or publication remains sparse | Read development and final counters together. Identify the reached gates, repeated executables, and locally queued results. Compare central results with the worker's generation and outbox. |
| You need to stop or back up a long-running worker | Stop the unit gracefully and let the native process finish writing its checkpoint and caches. Preserve the generation directory and original contract alongside any operator-required market files. |

## Identify and interpret results

The **generation UUID and manifest digest** identify a centrally activated experiment and its worker state directory. The **evaluation context digest** binds results to the active policy, executor, and specific M1 and H1 archives. The **strategy identity** derives from the executable plan and risk parameters, so identical executables can result from different mutation paths or workers. A **work or attempt identity** tracks particular requested evaluation work. Keep these identities with exports when reviewing deduplication, resubmissions, and provenance. [Identity and context hashing](native/mgen2-market.c) · [Execution evidence](native/executor.c)

Reusing the exact contract and restoring compatible worker state preserves experiment identity. For reproducible research, also record the application revision, worker software and resources, starting checkpoint, observation boundaries, and whether hints or cached work contributed. CPU capacity, accelerator availability, and peer arrivals can change the path of a running search. An experiment fingerprint establishes which inputs and policy were used.

A pairing that offers the learned and unscored selectors the same mutation alternatives measures selection yield at a common opportunity count. For independent search comparisons, record the whole run and its budget. For performance after selection, freeze the selected rules and evaluation procedure before assessing an untouched market period. The contract's final historical interval can provide feedback to the search and belongs to that selection history. [Research protocol](../protocol.md) · [Working paper](../README.md#research-paper)

