# mvGP 1.2c

**Model-guided genetic programming for trading-rule research**

[Installation](#install-mvgp) · [Hints Hub](#mvhh-hints-hub) · [Market history](#1-export-market-history) · [Experiment policy](#2-prepare-an-experiment) · [Operations](#operate-an-installation) · [Research paper](#research-paper)

mvGP evolves populations of executable trading rules. At an eligible mutation opportunity, a gradient-boosted tree model scores edits to the current rule. The same search engine simulates the selected rules on historical data, measures their outcomes, and uses those observations to update the model. Each installation includes a command center and one or more worker processes. Operators supply their own market history and evaluation policy.

## How it works

```mermaid
flowchart LR
    P[Population] --> M[Eligible edits at broad, medium, and fine scales]
    M --> G[Guided or unscored selection]
    G --> D[Development simulation]
    D -->|Measured outcomes and margins| L[Boosted-tree learning]
    L -->|Score future edits| G
    D -->|Eligible rules| F[Final historical evaluation]
    F -->|Approved results| A[Command center archive]
    D -->|Selection feedback| P
    F -->|Contractual feedback| P
```

1. **Variation.** A native genetic program mutates rule structure and parameters across broad, medium, and fine scales. It deduplicates equivalent candidates within the search and reuses applicable evaluations.
2. **Model-guided selection.** The worker learns criterion-level outcomes and numerical margins. The unscored policy remains available to the search for paired comparisons. Which criteria guide a given run depends on its contract.
3. **Development evaluation.** The simulator evaluates trading rules with the development bars, execution assumptions, and limits declared by the operator. H1 signal inputs become available on bar close. Execution uses M1 bars.
4. **Final evaluation.** The compiled-in evaluator uses the bound policy, development windows, and final historical interval. Configured checks include yearly targets, walk-forward checks, execution stress, and Monte Carlo drawdown. The final period contributes declared feedback to the adaptive search. Use a separate untouched period for a confirmatory evaluation. [Research protocol](protocol.md)

## mvHH (Hints Hub)

The **HH** in **mvHH** stands for **Hints Hub**. A worker offers a representative trading rule from a family it has explored and shares the rule's measured development evidence. The hub relays that offer to compatible workers. The receiving worker decides whether to reuse the exact observation, mutate the donor rule and simulate the child, or continue its local search.

```mermaid
flowchart TD
    D["Donor worker selects an eligible rule from a local family"] --> H["mvHH Hints Hub relays the rule and development evidence"]
    H --> R{"Is the offer compatible?"}
    R -->|No| L["Continue local search"]
    R -->|Yes| E{"Same executable and evaluation context with complete evidence?"}
    E -->|Yes| C["Reuse the verified development observation"]
    E -->|No| M{"Does the donor meet the receiver's variation criteria?"}
    M -->|Yes| V["Mutate the donor and simulate the new rule"]
    M -->|No| L
    C --> S["Apply local selection criteria"]
    V --> S
    S -->|If eligible| F["Send the rule to final evaluation"]
```

The evidence can include net profit, trade counts, and drawdown from development. Exact reuse requires the same executable, risk settings, evaluation context, and coverage. A newly mutated rule earns its own outcome through simulation. The worker retains the final evaluation gates for any rule that advances.

## Comparative evidence

The working paper gave the tree-guided selector and an unscored genetic-programming baseline the same mutation choices. The guided selector passed the development checks more often in both observation intervals. A separate cohort also recorded more fresh admissions to the final evaluator under guidance. These outcomes measure how many useful candidates the search finds per proposal opportunity. [Working paper and research protocol](#research-paper)

## Deployment topology

```mermaid
flowchart LR
    MT[MetaTrader 5] -->|M1 and H1 CSV| I[Input preparation]
    R[Operator policy JSON] --> I
    I -->|Pinned contract and archives| C[Command center]
    C -->|Contract and archives| W1[Worker 1]
    C -->|Contract and archives| W2[Worker 2]
    W1 -->|Counters and approved results| C
    W2 -->|Counters and approved results| C
    W1 <-->|Peer hints| H[mvHH relay]
    W2 <-->|Peer hints| H
    C --> S[(SQLite archive)]
    C --- H
```

| Component | Source | Responsibility |
| --- | --- | --- |
| Command center | [`center/`](center/) | Distributes the experiment contract and content-addressed archives, receives authenticated worker events, stores results, and relays peer hints. |
| Worker | [`worker/`](worker/) | Runs the C search engine, boosted-tree training, the historical simulator, and the embedded final evaluator. |
| History export | [`tools/ExportMvGPHistory.mq5`](tools/ExportMvGPHistory.mq5) | Downloads M1 and H1 history through the logged-in MetaTrader 5 terminal. |
| Input preparation | [`tools/prepare.py`](tools/prepare.py) | Builds binary market archives and pins their SHA-256 digests to an experiment contract. |
| Installer | [`install/install.sh`](install/install.sh) | Builds the selected role, prepares its file-based configuration, and installs and starts its systemd unit. |

## Install mvGP

Build natively on each 64-bit Linux host with systemd. The commands below use Debian or Ubuntu package names. The command center can share a host with a worker. The installer sets up one worker service per host, with a dedicated service account and persistent state directory for each role.

Allow TCP `8667` for signed worker RPC and TCP `8666` for peer hints from worker hosts to the command center. Use trusted private IPv4 addresses or a VPN for both ports. The protocol authenticates worker messages using per-worker keys. Place the network transport inside your trusted network because the payloads travel as plaintext.

### 1. Export market history

On the MetaTrader 5 computer, connect to the broker from which you are authorized to obtain history. In the terminal, use **File → Open Data Folder** and copy `tools/ExportMvGPHistory.mq5` into `MQL5/Scripts`. Open the script in MetaEditor, select **Compile**, refresh **Navigator → Scripts**, and run it on a chart.

| Script input | Value |
| --- | --- |
| `HistorySymbol` | The broker's symbol, including any suffix. An empty value selects the chart symbol. |
| `FromUtc`, `UntilUtc` | UTC hour boundaries. The start is inclusive and the end is exclusive. Use fully closed hours covered by the broker's history. |
| `BrokerUtcOffsetMinutes` | The historical broker clock minus UTC, in whole hours expressed in minutes. Split the export at each offset change. |
| `OutputPrefix` | A different filename prefix for each exported span. |

The script writes `<prefix>-m1.csv` and `<prefix>-h1.csv` in `MQL5/Files` and prints the price precision in the terminal log. For multiple spans, concatenate each timeframe's files in UTC order and keep one header per combined file. Use the same feed, symbol, and price basis for both timeframes. For long downloads increase **Tools → Options → Charts → Max bars in chart** and restart the terminal before exporting. Broker coverage determines how much history is available. [MetaTrader 5 `CopyRates` reference](https://www.mql5.com/en/docs/series/copyrates)

Existing exports are also accepted if they have the CSV header `timestamp,open,high,low,close,tick_volume`, ascending unique UTC bar-open timestamps, bid prices, and integer tick volumes. Preserve the original H1 tick counts. Input preparation checks H1 OHLC against M1 for each signal hour and preserves gaps in the observed bars.

### 2. Prepare an experiment

On the command center host, clone the repository and install the compiler and runtime tools.

```sh
sudo apt-get update
sudo apt-get install build-essential git jq openssl pkg-config python3 libevent-dev libjson-c-dev libssl-dev libsqlite3-dev zlib1g-dev
git clone https://github.com/Investments-RO/mvgp.git
cd mvgp
```

Create a local `policy.json` with the following fields. Specify thresholds and costs in the units below. Use JSON numbers and booleans for those field types.

| JSON field | Meaning |
| --- | --- |
| `symbol`, `digits` | Instrument identifier and broker price precision, with `digits` between 0 and 6. |
| `account.currency`, `account.deposit`, `account.leverage` | `USD`, positive starting account value, and integer leverage ratio. |
| `simulation_risk.start_hour`, `end_hour`, `close_friday`, `friday_close_hour` | UTC execution hours and Friday closing rule. Start is 0–23 and end is 1–24. Use a boolean for `close_friday`. |
| `simulation_risk.max_lot`, `max_risk_pct`, `commission_per_unit` | Maximum lot size, per-position risk limit in percent, and per-unit commission. Zero uses the evaluator's unset limit for `max_lot` and `max_risk_pct`. |
| `recent_from` | UTC date for the start of the recent development interval. |
| `windows` | Array of 1–8 objects with `train_from`, `train_to`, and `oos_to`. The next `train_to` equals the previous `oos_to`. The final `oos_to` equals `rules.holdout_from`. |
| `rules.holdout_from`, `rules.through` | January 1 of the final period and its last inclusive UTC date in the same calendar year. Dates use `YYYY-MM-DD`. |
| `rules.periods` | Array of objects with `year` and optional `profit_cents` and `min_trades`. Cover each calendar year in development and the final period once. The engine accepts 1–16 development years. |
| `rules.execution.fixed_lots_without_stop`, `rules.execution.spread_points` | Fixed trade size in hundredths of a lot as a number of lots, and optional spread in price points. |
| `rules.execution.risk_domain.with_stop.min_bp`, `max_bp`, `reference_bp` | Risk as basis points of equity at entry. `min_bp` and `max_bp` are required. Optional `reference_bp` must fall inside those limits. |
| `rules.commission_per_side`, `rules.max_daily_loss_pct`, `rules.max_drawdown_pct`, `rules.max_spread_points` | Optional commission as a fraction of executed notional per side, loss and drawdown percentages, and spread limit in points. |
| `rules.walk_forward`, `rules.minimum_positive_windows` | Optional walk-forward object with `windows` and `training_fraction` plus an optional minimum number of positive windows. `training_fraction` is between 0 and 1. |
| `rules.execution_stress` | Optional `spread_pct`, `slippage_points`, and `minimum_net_profit_cents`. The first two specify the stress applied by the simulator. |
| `rules.monte_carlo` | Optional `runs`, `drawdown_percentile`, `confidence_pct`, and `block_size` as a positive integer or `sqrt_trades`. A drawdown limit activates the drawdown gate. |

Use an optional `rules.rule_modes` object to assign `enabled`, `observe`, or `disabled` to individual criteria. For example, rule names include `local.annual_profit.<year>`, `local.annual_trades.<year>`, `local.max_drawdown`, `final.holdout.net_profit`, `final.holdout.trades`, `final.holdout.max_drawdown`, `final.walk_forward.positive_windows`, `final.walk_forward.aggregate.max_drawdown`, `final.walk_forward.stress.net_profit`, `final.walk_forward.stress.max_drawdown`, `final.monte_carlo.shuffle_drawdown`, and `final.monte_carlo.block_bootstrap_drawdown`. Supply the associated threshold and settings for every enabled or observed rule. Criteria omitted from an explicit `rule_modes` object are disabled.

The H1 signal schedule, M1 execution schedule, and native evaluator protocol are set by input preparation. Use bid OHLC and align window dates with periods that have enough market data for the strategy evaluator. Leave `rules.execution.require_mt5_parity` unset or `false` for the embedded evaluator.

```sh
python3 tools/prepare.py /path/to/policy.json /path/to/minutes.csv /path/to/hours.csv ./inputs
```

The output contains `contract.json` and two files named by their SHA-256 digest. An input directory represents one experiment generation. Keep it to reinstall that generation with the same archives and policy. Preparing a new input directory creates a new generation and dataset identifier.

### 3. Install the command center

Create an independent token for each worker ID you plan to use. The supported IDs are `1` through `4`. Keep the files outside the Git checkout and deliver each worker only its own token over a secure channel.

```sh
install -d -m 0700 "$HOME/mvgp-keys"
(umask 077 && openssl rand -hex 32 > "$HOME/mvgp-keys/worker-1.token")
sudo bash install/install.sh center ./inputs 'CENTER_LISTEN_IPV4' 1 "$HOME/mvgp-keys/worker-1.token"
```

Replace `CENTER_LISTEN_IPV4` with an address on the command center that workers can reach. Add further ID and token-path pairs to register more workers. The service configures the RPC and peer-hint listeners on the same address and persists its records under `/var/lib/mvgp-center`.

### 4. Install each worker

On each worker host, fetch the same repository revision as the command center. Transfer the worker's token to a file readable by the system administrator. Use the ID registered for that token.

```sh
sudo apt-get update
sudo apt-get install build-essential git jq libjson-c-dev libssl-dev zlib1g-dev
git clone https://github.com/Investments-RO/mvgp.git
cd mvgp
sudo bash install/install.sh worker 'CENTER_IPV4' 1 /path/to/worker-1.token
```

Replace `CENTER_IPV4` with the command center's reachable address. The installer builds the native worker, downloads the contract and both archives via authenticated RPC, and starts `mvgp-worker.service`. The worker keeps its model, caches, and outbox in a generation-specific directory under `/var/lib/mvgp-worker`. Add a percentage from `1` through `100` after the token path to limit compute usage. Append `--cuda` on hosts with a compatible NVIDIA GPU, driver, and CUDA toolkit containing `nvcc`, `cuda.h`, and `nvml.h`. The embedded evaluator continues to apply the same contract.

## Operate an installation

| Action | Command |
| --- | --- |
| Read command center logs | `sudo journalctl -u mvgp-center.service -f` |
| Read worker logs | `sudo journalctl -u mvgp-worker.service -f` |
| Inspect worker activity | `sudo -u mvgp-center /opt/mvgp/center/current/mvgp-center status /opt/mvgp/center/current/config.json` |
| Export search counters | `sudo -u mvgp-center /opt/mvgp/center/current/mvgp-center counters /opt/mvgp/center/current/config.json` |
| Export archived results | `sudo -u mvgp-center /opt/mvgp/center/current/mvgp-center results /opt/mvgp/center/current/config.json` |
| Stop one role | `sudo systemctl stop mvgp-center.service` or `sudo systemctl stop mvgp-worker.service` |

The active release, JSON role configuration, and private token files are stored under `/opt/mvgp/<role>/current`. Keep the center's SQLite archive and worker state directories with your operational backups. Rerun the installer with the same inputs and updated sources to upgrade. For a new experiment generation, stop workers, install the new inputs on the center, then reinstall workers to fetch the new contract and archives.

The archive contains historically evaluated rules for the operator's research workflow. Profit, drawdown, and admission thresholds describe the configured simulation. A separately scoped, untouched period is needed to assess performance after selection.

## Research paper

**Model-Guided Variation in Genetic Programming**

*Selecting Trading-Rule Mutations with Gradient-Boosted Trees*

[Marian Vasile](https://marianvasile.com) · Working paper, version 1.2c

- [Download the paper (PDF)](https://github.com/Investments-RO/mvgp/releases/download/v2026.11.29/Model-Guided-Variation-in-Genetic-Programming.pdf)
- [Cite the preprint on Zenodo](https://doi.org/10.5281/zenodo.24658477)
- [Prospective comparison protocol](protocol.md)
