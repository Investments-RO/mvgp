# mvGP 1.2c · Algorithmic Trading Strategy Discovery

![mvGP 1.2c evolves trading rules by generating mutations, ranking the candidates with a learned selector and evaluating the selected rules.](docs/figures/mvgp-hero.svg)

[![mvXGBoost in the 15-model offline benchmark. Brier error reduction of 59.81% and MAE reduction of 65.31% relative to constant references. Mean scoring time of 13.66 microseconds per candidate.](docs/figures/mvxgboost-results-strip.svg)](#fifteen-model-benchmark)

| **README** | [Command Center](center/README.md) | [Worker](worker/README.md) | [mvHH (Hints Hub)](docs/mvhh/README.md) | [mvXGBoost](docs/mvxgboost/README.md) | [mvOrchestrate](docs/mvorchestrate/README.md) |
| :---: | :---: | :---: | :---: | :---: | :---: |

**Generate and backtest rule-based trading strategies with a self-hosted C engine.**

mvGP combines **genetic programming** and **machine learning** for automated trading strategy discovery. It evolves entry, exit, and risk rules, backtests them on historical market data, and uses its native tree booster **mvXGBoost** to rank the next mutations.

| [Compare all 15 models](#fifteen-model-benchmark) | [Run your first experiment](#install-mvgp) | [See the architecture](#deployment-topology) |
| --- | --- | --- |
| See how the selectors perform on one held-out cohort, overall and by rule. | Export MetaTrader 5 data and install the center and Linux workers. | Follow market data, worker reports, and shared rules through the system. |

[15-model benchmark](#fifteen-model-benchmark) · [Model roster](#model-comparison-roster) · [Eight-model results](#eight-model-follow-up) · [Six-model pilot and CPU cost](#offline-model-benchmark) · [**mvHH in action**](#mvhh-hints-hub) · [Search and simulation](#how-it-works) · [Activate new inputs](#activate-a-new-experiment) · [Operations](#operate-an-installation) · [Paper and citation](#research-paper)

## Fifteen-model benchmark

The **30 November 2026** offline benchmark evaluated 15 strategy selectors against the same **789 held-out candidates from 644 strategy families**. The frozen corpus contained **7,402 candidates from 5,133 families**. Every candidate had an executable strategy tree. The development partitions contained 4,800 training, 845 calibration, and 968 tuning candidates. Strategy families stayed within a single partition.

**mvXGBoost led on pass probability** with **59.81% lower Brier error** than the constant reference. **mvStrategyEncoder led on the distance to the rule threshold** with **65.85% lower MAE**. **mvCatBoost** recorded the shortest mean scoring time at **9.85 µs per candidate**, followed by **mvXGBoost** at **13.66 µs**.

![Horizontal bars compare all 15 models. mvXGBoost has the greatest Brier reduction at 59.81%, and mvStrategyEncoder has the greatest MAE reduction at 65.85%. Longer bars are better.](docs/research/fifteen-model-macro.png)

<details>
<summary>Exact scores and mean inference time for all 15 models</summary>

| Model | Brier error reduction ↑ | MAE reduction ↑ | Mean scoring time (µs/candidate) ↓ |
| --- | ---: | ---: | ---: |
| **mvXGBoost** | **59.81%** | 65.31% | 13.66 |
| mvCatBoost | 57.76% | 62.48% | **9.85** |
| mvMLP | 44.42% | 54.96% | 71.33 |
| mvDCNv2 | 41.47% | 63.65% | 123.39 |
| **mvStrategyEncoder** | 41.38% | **65.85%** | 445.79 |
| mvTabM | 40.85% | 59.31% | 275.95 |
| mvIQN | 40.80% | 62.05% | 78.48 |
| mvQRDQN | 40.80% | 57.02% | 82.05 |
| mvTabR | 37.80% | 56.80% | 117.90 |
| mvLSTM | 36.96% | 60.07% | 363.77 |
| mvGNN | 35.54% | 51.55% | 250.38 |
| mvFTTransformer | 32.12% | 60.33% | 172.36 |
| mvMMoE | 31.88% | 59.00% | 77.27 |
| mvTabICLv2 | 25.95% | 52.06% | 501,297.70 |
| mvNODE | 24.49% | 55.52% | 150.43 |

Scoring time is the mean wall-clock time per candidate across the 789 held-out candidates in this run. It excludes training and backtesting. mvTabICLv2 uses the official pretrained TabICLv2 weights and labeled examples as context.

</details>

### Pass probability by rule

![Brier error reduction for all 15 models by rule. Violet marks lower scores and yellow marks higher scores. Zero matches the reference. The 2025 profit rule has an unavailable probability score.](docs/research/fifteen-model-brier-by-rule.png)

### Distance to the threshold by rule

![MAE reduction for all 15 models by rule, on the same percent scale as the Brier heatmap. Violet marks lower scores and yellow marks higher scores.](docs/research/fifteen-model-mae-by-rule.png)

**Read the scale.** Yellow marks higher scores and violet marks lower scores. **+50%** means the model cut the reference error in half. **0%** matches the reference, and **negative values** indicate higher error. Gray cells marked **N/A** have no comparable score.

All 15 models had full coverage on the common set for each metric. Brier uses **5,813 pass or fail labels across 10 rules**, with the pass rate in calibration as its reference. MAE uses **6,102 exact margins across 11 rules**, with the mean training margin as its reference. The 2025 profit rule had 539 known failures and no scored pass probabilities. The eight final-stage rules had no observed labels in this cohort. Both averages give their eligible rules equal weight.

The study used a single family-hash shard, one initialization per model (seed 7087), and native model defaults. The training cap was 8,192 eligible labels per target. The order reports observed offline prediction error on this cohort. [Model inputs and offline methodology](docs/research/model-comparison.md#measure-prediction-quality-offline)

## Model comparison roster

The research worker extends the comparison to additional tabular architectures. The latest research implementation also adds **mvStrategyEncoder**, which learns a representation from the executable strategy trees and then predicts rule outcomes.

![Fifteen mvGP research models grouped into six architecture families, including mvStrategyEncoder for executable strategy trees.](docs/research/model-family-map.svg)

[How each selector works](docs/research/model-comparison.md#the-selectors) · [Strategy encoding and model weights](docs/research/model-comparison.md#strategy-encoding-and-model-weights)

## Eight-model follow-up

The follow-up evaluated **8 models on 6,754 candidates from 5,735 held-out strategy families**. It adds the experimental quantile models **mvIQN** and **mvQRDQN**. Families, parents, and executable candidates already seen in the earlier corpus were excluded. Each rule score averages five initializations. The overall scores give equal weight to the 11 measured local criteria.

### Overall prediction error

![Brier and MAE error reduction for all eight models. mvXGBoost leads on both reported metrics with 68.03% Brier error reduction and 61.32% MAE reduction.](docs/research/eight-model-macro.png)

Brier error compares predicted pass probabilities with observed outcomes. MAE measures the absolute error in the predicted margin to the rule threshold. Their constant references use the calibration pass rate and the training mean margin, respectively. The plots show relative error reductions against those references.

<details>
<summary>Exact results for all eight models</summary>

| Model | Brier error reduction | MAE reduction |
| --- | ---: | ---: |
| **mvXGBoost** | **68.03%** | **61.32%** |
| mvCatBoost | 62.74% | 59.05% |
| mvTabM | 58.79% | 58.19% |
| mvMLP | 56.76% | 55.31% |
| mvLSTM | 53.20% | 56.61% |
| mvIQN | 51.71% | 56.74% |
| mvQRDQN | 51.71% | 55.67% |
| mvGNN | 47.49% | 49.38% |

</details>

### Pass-probability predictions by rule

![Color heatmap of Brier error reduction for all eight models on all eleven local criteria.](docs/research/eight-model-brier-by-rule.png)

### Margin predictions by rule

![Color heatmap of MAE reduction for all eight models on all eleven local criteria. It uses the same percent scale as the Brier heatmap.](docs/research/eight-model-mae-by-rule.png)

The models covered **53,497 known pass or fail outcomes** and **51,204 exact margins** across the local rules. The eight final-stage rules had zero observed labels in this cohort, so the averages apply to local criteria. [Offline study methodology](docs/research/model-comparison.md#measure-prediction-quality-offline)

## Offline model benchmark

The earlier offline pilot compared **mvXGBoost, mvCatBoost, mvTabM, mvMLP, mvLSTM, and mvGNN**. Of **61,260 candidates**, it reserved **7,642 from 6,126 strategy families** for evaluation. Fitting, calibration, and tuning used separate families. The charts cover the **11 local rules** with known outcomes in the held-out split.

### Prediction quality across six models

![Offline benchmark. mvXGBoost led the six models with a 67.76% reduction in Brier error and a 62.86% reduction in mean absolute error relative to constant references.](docs/research/pilot-predictive-quality.png)

**Brier error** measures the quality of a condition's predicted pass probability. Its reference is the pass frequency in the calibration split. **Mean absolute error (MAE)** measures how far the predicted margin is from the observed margin to the threshold. Its reference is the mean margin in the training split. The benchmark gives each measured rule equal weight.

### Predictive quality and CPU cost

![Scatter plot of the six models. The horizontal log scale shows median CPU inference time per candidate. The vertical scale shows Brier error reduction.](docs/research/pilot-quality-vs-cost.png)

Each point uses the median time to score one candidate across all available criteria in the pilot's CPU run. **mvXGBoost** had the lowest median inference time at **15.94 µs per candidate** and the largest reduction in Brier error. Training time and end-to-end simulation are separate measurements.

### Validation on a later cohort

![Paired validation intervals on a later cohort. Choosing the model by rule improved Brier error reduction by 2.79 percentage points and MAE reduction by 3.17 percentage points relative to historical mvXGBoost.](docs/research/pilot-temporal-validation.png)

The frozen per-rule selector improved on historical mvXGBoost across **58,441 candidates from 48,093 families** after excluding overlap with the earlier cohort. The intervals are paired at the strategy-family level. These outcomes measure predictions of historical rule checks. [Offline study methodology](docs/research/model-comparison.md#measure-prediction-quality-offline)

## mvHH (Hints Hub)

The **HH** in **mvHH** stands for **Hints Hub**. It lets workers build on rules their peers have explored. Each offer carries a representative rule and measured development evidence. The command center relays it within the active experiment while each worker keeps its own population, learned models, and run state. [Full mvHH guide](docs/mvhh/README.md)

### What workers share

![The donor sends a representative rule and measured development evidence through the scoped Hints Hub relay. Both workers keep their own population, model and checkpoint.](docs/figures/mvgp-hints-evidence.svg)

### How a worker uses an offer

The receiver reconstructs the donor in its own rule grammar and checks that the executable matches the offer. It considers donors from families with sufficient local evaluations, grouped by strategy structure and trade direction.

![The Hints Hub relays an offer within the active experiment. The receiving worker verifies it and chooses exact evidence reuse, donor variation with local replay, or continued local search.](docs/figures/mvgp-hints-hub.svg)

### Reuse and variation

**Exact reuse** is available when the donor and recipient identify the same executable under the same risk settings and evaluation context. The worker also requires a complete development observation, a match to the applicable window, and a recorded trade-ledger digest. If the recipient already has an applicable local observation, the offer can supply material for variation. Evidence can include net profit, trade counts, and drawdown over the relevant development coverage.

**Donor variation** reconstructs the rule and proposes an edit in an eligible search slot. The resulting child has its own executable identity and runs in the receiving worker's simulator. When a transfer comparison completes, the peer-derived candidate and its local alternative each receive a development outcome. A rule that advances remains subject to the final evaluator and the same policy as local rules. [Worker hint construction and evidence checks](worker/native/mgen2.c)

**Local search** continues when a worker has no usable offer, the donor is incompatible, or no eligible slot is available.

<details>
<summary>How offers are counted and scoped</summary>

Available offers, accepted transfer opportunities, and completed comparisons count successive stages of the exchange. When the command center activates a new experiment, workers rejoin the relay under the new scope after switching snapshots. The generation and evaluation fingerprints identify the evidence each worker can use. Previous observations remain research records for their original context. [Hints client](worker/native/mgen-hints.c) · [Relay](center/mgen-hints-core.c)

</details>

## Quantitative trading research workflows

Run backtests on one Linux worker or distribute the strategy search across several machines. Set historical data and risk criteria once at the command center. Workers follow the active experiment over authenticated TCP and preserve their own search state. Through **mvHH**, each worker can build on rules that other workers explored and reuse applicable evidence.

The command center, worker, installer, synchronization supervisor, and archive builder are native C programs. Configuration uses files and command arguments. The MetaTrader 5 exporter uses MQL5, and the optional accelerator uses CUDA.

| Research task | What you can do with mvGP |
| --- | --- |
| Automated strategy generation | Evolve executable entry and exit rules with genetic programming and rank promising edits with **mvXGBoost**. [Strategy search and model feedback](#search-and-model-feedback) |
| MetaTrader 5 historical data and backtesting | Export MT5 OHLC and tick volume to CSV. Replay H1 signals and M1 execution with configurable spread, commissions, and position sizing. [MT5 data export](#1-export-market-history) · [Trading costs and execution](#execution-assumptions) |
| Walk-forward analysis and risk testing | Set out-of-sample windows within development. Apply drawdown and trade-count limits, then configure slippage stress and Monte Carlo drawdown checks. [Backtest metrics and validation](#what-the-simulator-measures) |
| Distributed strategy optimization | Run independent search populations on Linux workers, share donor rules through **mvHH**, and inspect experiment reports and archived strategies at the center. [Distributed backtesting setup](#deployment-topology) |

## How it works

```mermaid
flowchart LR
    P[Population] --> M[Eligible edits at broad, medium, and fine scales]
    M --> G[Guided or unscored selection]
    G --> D[Development simulation]
    D -->|Measured outcomes and margins| L[mvXGBoost boosted-tree learning]
    L -->|Score future edits| G
    D -->|Eligible rules| F[Final historical evaluation]
    F -->|Approved results| A[Command center archive]
    D -->|Selection feedback| P
    F -->|Contractual feedback| P
    classDef search fill:#202d50,stroke:#789cf7,color:#f3f7ff
    classDef evidence fill:#10383e,stroke:#56debf,color:#e9fffa
    classDef decision fill:#352853,stroke:#b496ff,color:#fbf5ff
    class P,M,D,F search
    class L,A evidence
    class G decision
```

### Search and model feedback

The genetic program works with systematic trading rules that specify entries, exits, trade direction, and risk settings. Rule families include formula expressions, exponential moving averages (EMA), relative strength index (RSI), and price channels. Variation changes rule structure or parameters, from broad edits to fine adjustments. A proposal is one potential edit presented to the selector. A candidate is the executable rule that results from applying an edit. Independent search paths can produce the same executable and risk configuration. The worker checks candidate identity and can reuse an applicable evaluation, so proposal counts and exact backtest counts measure different work. [Strategy rule families](worker/native/mgen2-genome.c)

The selector predicts criterion-level outcomes and margins. A margin expresses distance from a specific threshold, for example the amount by which net profit clears a minimum or drawdown stays below a maximum. The model trains on observations from historical replay. The learning code distinguishes a measured failure from a criterion the simulator never reached. It calibrates pass probabilities and checks numerical margins against reference predictions before using them for guidance. [Learning and promotion](worker/native/mvgp-learning.c) · [Criterion models and calibration](worker/native/mvgp-prediction.c)

Where the search compares a challenger with an unscored selector, both are offered the same mutation menu. If their picks coincide, one exact result can be credited to both. The evaluator remains responsible for the actual gate decisions. A score supplies a ranking of proposed mutations and can affect what the evolving population explores next. This is why choice-level gains and independent run-level gains need separate measurements. [Search engine](worker/native/mgen2.c) · [Research protocol](protocol.md)

| Item | What it identifies |
| --- | --- |
| Candidate identity | The executable rule and risk parameters used to distinguish strategies. |
| Evaluation context | The applicable policy, validation executor, and specific M1 and H1 archives. An evaluation result belongs to this context. |
| Experiment generation | One centrally activated run scope, identified by a generation and the manifest digest. It bounds the state the workers resume. |
| Evaluation attempt | A submission of a particular strategy for evaluation. Retried submissions can refer to the same attempt. |

### What the simulator measures

The native C backtesting engine replays historical market data on the development split defined in the contract. It applies the configured account settings, risk, trade schedule and price precision while measuring criteria such as yearly net profit, trade count and drawdown. The strategy consumes H1 signals at bar close, while execution uses M1 bars. Hourly open timestamps identify interval boundaries and are distinct from the time at which the completed bar becomes available to a strategy.

The embedded final evaluator applies the final evaluation policy inside the worker. Fresh final evaluation is needed when an eligible candidate has no matching usable verdict in its evaluation context. Final evaluation may run contractual historical checks over several scopes.

| Scope | What it measures |
| --- | --- |
| Development history | Candidate performance on the bars used to develop the search. The contract can require per-year profitability and activity. |
| Final historical interval | Candidate net profit, activity and risk on the contract's final period, subject to the selected rules. |
| Walk-forward windows | Chronologically defined development windows, with distinct training and out-of-sample boundaries inside development. Configured checks can include positive-window counts and aggregate drawdown. |
| Execution stress | Re-evaluation under configured spread and slippage changes, with associated profit and risk limits. |
| Monte Carlo | Drawdown under randomized trade sequences or circular block resampling, when those checks are enabled. These checks act on simulated outcomes and estimate sensitivity to trade sequence. |

Criteria can be enabled as blocking gates, observed for evidence, or disabled. A gate can terminate an evaluation before later checks run. For a particular attempt, a missing later outcome means the check has no recorded result. Record the number of attempts that reached each check when interpreting diagnostic frequencies. [Development and final evaluation](worker/native/mgen2-evaluate.c) · [Rule modes](#configure-validation-rules)

### Execution assumptions

The market archives contain bid OHLC and tick counts. The simulator applies the specified spread and commissions and reconstructs execution from the available bars. The contract controls which UTC hours permit trading, Friday closing behavior, deposit, leverage, and position risk. Fixed-lot rules without stops and risk-at-entry rules with stops have distinct sizing semantics. A strategy report is meaningful alongside those settings because the same executable can produce a different path under different prices, fills, costs, or size constraints. [Simulator](worker/native/engine.c) · [Execution implementation](worker/native/executor.c)

The final historical interval can return declared net-profit feedback to the adaptive search. That makes the interval part of strategy selection even though its bars are reserved from the generator's development inputs. To estimate performance after selection, freeze the candidate-selection procedure and evaluate the chosen strategies on a separate market interval that has had no influence on the search. [Research protocol](protocol.md)

## Comparative evidence

The working paper gave the tree-guided selector and unscored genetic-programming baseline the same mutation menus, with one choice per selector per opportunity. The guided selector passed the development checks more often in both observation intervals. A separate cohort also recorded more fresh admissions to the final evaluator under guidance. [Working paper and research protocol](#research-paper)

| Research question | Unit and endpoint |
| --- | --- |
| Does guidance select more candidates that pass the local checks? | Paired mutation opportunities in completed rounds, counting credited local development passes. |
| Do local passes create new final-evaluation work? | Separate paired cohort that records both local passage and fresh evaluator admissions. A local pass can already have an applicable result. |
| Which rules first entered downstream paper trading? | Distinct strategy identities at first admission, grouped by recorded origin. Admission totals depend on how many opportunities went to each origin. |
| How did admitted strategies perform in historical replay? | Independent simulated accounts for a selected cohort, using the same historical market path and the specified execution costs. |
| What changes when a worker accepts a peer hint? | Completed transfer comparisons between the receiver's local candidate and the peer-guided alternative. |

Equal proposal opportunities make the paired comparison informative about candidate selection at a common choice count. That design leaves wall-clock time, search-run success, and subsequent market returns as separate questions. A run-level experiment can match its initial population, seed blocks, data, rules and stopping budget. Report both the number of candidate choices and the number of exact evaluations, especially when two approaches share observations at different rates. [Prospective protocol](protocol.md)

The learned selector uses an XGBoost-style histogram tree booster within genetic programming. Its paired comparison is with unscored selection within the same search. External LSTM models, standalone XGBoost predictors, AlphaGen and AlphaQCM would need a shared task and a common evaluation protocol for a numerical comparison with mvGP. The AlphaGen and AlphaQCM papers study cross-sectional stock signals and use correlations with forward returns. In mvGP the reported development outcomes describe executable rule evaluations, and historical profit is measured in simulated account currency. [XGBoost paper](https://doi.org/10.1145/2939672.2939785) · [AlphaGen paper](https://arxiv.org/abs/2306.12964) · [AlphaQCM paper](https://proceedings.mlr.press/v267/zhu25ag.html)

The worker comparison gives pairs of native selectors the same trading-rule mutation menus. It measures inference time, agreement between model picks, and first admission of distinct rules to paper trading. The [offline benchmark](#offline-model-benchmark) separately measures prediction error and CPU inference cost. [Model comparison methodology](docs/research/model-comparison.md)

[![Open the comparison study. Two selectors rank the same mutation menu, then the worker evaluates their chosen trading rules.](docs/research/model-comparison-flow.svg)](docs/research/model-comparison.md)

## Deployment topology

![Deployment topology. MetaTrader 5 history and the operator policy form one active experiment. The center distributes it, collects results from C workers, and relays peer offers through mvHH.](docs/figures/mvgp-deployment.svg)

| Component | Guide or source | Responsibility |
| --- | --- | --- |
| Command Center | [Installation and operations](center/README.md) | Publishes the active contract and market archives, tracks workers and stores qualified results. |
| Worker | [Installation and search lifecycle](worker/README.md) | Runs the C search engine, boosted-tree training, historical simulations, and the embedded final evaluator. |
| mvHH (Hints Hub) | [Exchange and evaluation evidence](docs/mvhh/README.md) | Relays compatible donor rules and their development observations between workers. |
| mvXGBoost | [Model, scoring, and promotion](docs/mvxgboost/README.md) | Learns from measured outcomes and ranks new mutations inside each worker. |
| History export | [`tools/ExportMvGPHistory.mq5`](tools/ExportMvGPHistory.mq5) | Downloads M1 and H1 history through the logged-in MetaTrader 5 terminal. |
| Input preparation | [`tools/mvgp-prepare.c`](tools/mvgp-prepare.c) | Builds binary market archives and pins their SHA-256 digests to an experiment contract. |
| Installer | [`install/mvgp-install.c`](install/mvgp-install.c) | Builds the selected role, prepares its file-based configuration, and installs and starts its systemd unit. |
| Worker supervisor | [`worker/native/mvgp-supervisor.c`](worker/native/mvgp-supervisor.c) | Tracks the active experiment, verifies its archives, and switches the native search to the confirmed inputs. |

### Choose your role

[Market data and policy](#1-export-market-history) · [Command Center guide](center/README.md) · [Worker guide](worker/README.md) · [Hints Hub guide](docs/mvhh/README.md)

<details>
<summary><strong>Research operator</strong> · export history and define the evaluation</summary>

Use the same source for M1 execution bars and H1 signal bars. Decide the development and final interval boundaries before preparing the contract, then define the account, risk domain, session hours, costs, and acceptance criteria. The preparation command writes a complete input directory. The command-center operator needs that directory to start or update the experiment. [Market history](#1-export-market-history) · [Experiment policy](#2-prepare-an-experiment)

</details>

<details>
<summary><strong>Command center</strong> · manage the active experiment and collect results</summary>

Install the center on a reachable private IPv4 address, configure the worker identities and their individual tokens, and keep the SQLite state backed up. An experiment update takes one prepared input directory. The center makes the new experiment available on the installed address and workers discover it at their next poll. [Center installation](#3-install-the-command-center) · [Activate an experiment](#activate-a-new-experiment)

</details>

<details>
<summary><strong>Worker host</strong> · run the search and join the Hints Hub</summary>

Install the worker with its registered ID, token file, and the center's private IPv4 address. The systemd service establishes the active contract before starting the search. Routine data and policy changes come from the center. Configure CPU usage and the optional CUDA module when installing worker software. [Worker installation](#4-install-each-worker)

</details>

The command center handles coordination and archives. The compute-intensive work happens on worker hosts. Each worker can be sized independently. You can put both roles on the same machine and keep their services, files, and identities distinct. Workers exchange hints through the center.

## Install mvGP

| [Export history](#1-export-market-history) | [Prepare the experiment](#2-prepare-an-experiment) | [Install the center](#3-install-the-command-center) | [Install each worker](#4-install-each-worker) |
| --- | --- | --- | --- |
| Download M1 and H1 bars. | Pin the market archives and evaluation policy. | Activate the contract and register worker identities. | Fetch the active inputs and start the native search. |

Build natively on each 64-bit Linux host with systemd. The commands below use Debian or Ubuntu package names. The installer sets up one worker service per host, with a dedicated service account and persistent state directory for each role. MetaTrader 5 runs on the machine used to obtain broker history. The Linux roles use the prepared data files.

| Network requirement | Purpose |
| --- | --- |
| Worker to center on TCP `8667` | Authenticated RPC for contracts, market downloads, worker status, counters, and results. |
| Worker to center on TCP `8666` | Authenticated Hints Hub sessions. Workers send offers and receive peer evidence through this listener. |
| Synchronized system clocks | RPC authentication includes a timestamp. Synchronize the center and workers using the host's normal time service. |
| Trusted private IPv4 or VPN | Keep both listeners reachable on a protected network. The authenticated protocol uses direct TCP and carries plaintext payloads. |

> [!IMPORTANT]
> Register and distribute a separate private token per worker. Install the center on the network path that the worker configuration will use, and open the two listener ports only to the applicable worker hosts.

### 1. Export market history

Use the MQL5 exporter to download MetaTrader 5 historical OHLC bars and tick volume for backtesting. In the MT5 terminal, connect to the broker from which you are authorized to obtain history. Use **File → Open Data Folder** and copy `tools/ExportMvGPHistory.mq5` into `MQL5/Scripts`. Open the script in MetaEditor, select **Compile**, refresh **Navigator → Scripts**, and run it on a chart.

| Script input | Value |
| --- | --- |
| `HistorySymbol` | The broker's symbol, including any suffix. An empty value selects the chart symbol. |
| `FromUtc`, `UntilUtc` | UTC hour boundaries. The start is inclusive and the end is exclusive. Use fully closed hours covered by the broker's history. |
| `BrokerUtcOffsetMinutes` | The historical broker clock minus UTC, in whole hours expressed in minutes. Split the export at each offset change. |
| `OutputPrefix` | A different filename prefix for each exported span. |

The script writes `<prefix>-m1.csv` and `<prefix>-h1.csv` in `MQL5/Files` and prints the price precision in the terminal log. For multiple spans, concatenate each timeframe's files in UTC order and keep one header per combined file. Use the same feed, symbol, and price basis for both timeframes. For long downloads increase **Tools → Options → Charts → Max bars in chart** and restart the terminal before exporting. Broker coverage determines how much history is available. [MetaTrader 5 `CopyRates` reference](https://www.mql5.com/en/docs/series/copyrates)

Existing exports are also accepted if they have the CSV header `timestamp,open,high,low,close,tick_volume`, ascending unique UTC bar-open timestamps, bid prices, and integer tick volumes. Preserve the original H1 tick counts. Input preparation checks H1 OHLC against M1 for each signal hour and preserves gaps in the observed bars.

#### Prepare consistent M1 and H1 files

- **Use bar-open timestamps in UTC.** The CSV accepts an ISO timestamp with an explicit UTC marker, such as a final `Z`. M1 and H1 openings must align to their minute and hour boundaries. Preserve order after exporting or combining spans. The data-preparation command rejects duplicate or descending timestamps.
- **Use the broker's historical UTC offset.** For the MT5 script, specify the broker clock minus UTC over the selected span. If the offset changes during the full period, export each constant-offset span with its own filename prefix. Concatenate each timeframe separately in timestamp order. Keep the same symbol and precision across spans.
- **Preserve observed bars.** Natural gaps such as market closures remain gaps. Use the broker's reported tick count for each H1 bar. The archive builder checks the matching M1 open, high, low, and close for the UTC hour. A trailing hour ending before its last minute has a distinct archive boundary and can be omitted from the H1 binary while retaining its M1 bars.
- **Use consistent bid prices.** M1 and H1 need the same symbol, source and price convention. Price strings may use trailing decimal zeros up to the precision represented by the archive encoding. Nonzero digits beyond the declared precision are rejected.
- **Plan for broker and terminal coverage.** The script requests history in the logged-in terminal and checks whether the terminal has synchronized the requested range. If the broker cannot supply the first dates, choose a covered interval and align the policy to it. A high terminal bar limit allows available history to be fetched but cannot extend the broker's coverage.

The source CSV remains your record of the downloaded bar data. Archive hashes pin the exact inputs used for an experiment. For research reproducibility, retain the source files with their provenance, the export time boundaries, and the original broker symbol. Keep any broker-licensed data in storage that matches its redistribution terms. [MT5 export code](tools/ExportMvGPHistory.mq5) · [Native archive format writer](tools/market-archive.c)

### 2. Prepare an experiment

On the command center host, clone the repository and install the compiler and runtime tools.

```sh
sudo apt-get update
sudo apt-get install build-essential git openssl pkg-config libevent-dev libjson-c-dev libssl-dev libsqlite3-dev zlib1g-dev
git clone https://github.com/Investments-RO/mvgp.git
cd mvgp
```

Create a local `policy.json` with the following fields. Specify thresholds and costs in the units below. Use JSON numbers and booleans for those field types. The checked-in application leaves the instrument, dates and financial thresholds to the operator.

| JSON field | Meaning |
| --- | --- |
| `symbol`, `digits` | Instrument identifier and broker price precision, with `digits` between 0 and 6. |
| `account.currency`, `account.deposit`, `account.leverage` | `USD`, positive starting account value, and integer leverage ratio. |
| `simulation_risk.start_hour`, `end_hour`, `close_friday`, `friday_close_hour` | UTC execution hours and Friday closing rule. Start is 0–23 and end is 1–24. Use a boolean for `close_friday`. |
| `simulation_risk.max_lot`, `simulation_risk.max_risk_pct`, `simulation_risk.commission_per_unit` | Maximum lot size, per-position risk limit in percent, and per-unit commission. Zero leaves the respective maximum unset for `max_lot` and `max_risk_pct`. |
| `recent_from` | UTC date for the start of the recent development interval. |
| `windows` | Array of 1–8 objects with `train_from`, `train_to`, and `oos_to`. The next `train_to` equals the previous `oos_to`. The final `oos_to` equals `rules.holdout_from`. |
| `rules.holdout_from`, `rules.through` | January 1 of the final period and its last inclusive UTC date in the same calendar year. Dates use `YYYY-MM-DD`. |
| `rules.periods` | Array of objects with `year` and optional `profit_cents` and `min_trades`. Cover each calendar year in development and the final period once. The engine accepts 1–16 development years. |
| `rules.execution.fixed_lots_without_stop`, `rules.execution.spread_points` | Fixed position size expressed in lots, with hundredth-lot increments, and optional spread in price points. |
| `rules.execution.risk_domain.with_stop.min_bp`, `max_bp`, `reference_bp` | Risk as basis points of equity at entry. `min_bp` and `max_bp` are required. Optional `reference_bp` must fall inside those limits. |
| `rules.commission_per_side`, `rules.max_daily_loss_pct`, `rules.max_drawdown_pct`, `rules.max_spread_points` | Optional commission as a fraction of executed notional per side, loss and drawdown percentages, and spread limit in points. |
| `rules.walk_forward`, `rules.minimum_positive_windows` | Optional walk-forward object with `windows` and `training_fraction` plus an optional minimum number of positive windows. `training_fraction` is between 0 and 1. |
| `rules.execution_stress` | Optional `spread_pct`, `slippage_points`, and `minimum_net_profit_cents`. The first two specify the stress applied by the simulator. |
| `rules.monte_carlo` | Optional `runs`, `drawdown_percentile`, `confidence_pct`, and `block_size` as a positive integer or `sqrt_trades`. A drawdown limit activates the drawdown gate. |

#### Set the historical boundaries

The first UTC date present in the M1 file determines the first development year. Development ends at `rules.holdout_from`, which starts the final interval on January 1. The inclusive `rules.through` must fall in that same final year and inside the market coverage. Provide one `rules.periods` entry per year from the start of development through the final interval. If a year begins with a market closure, use the observed data around the boundary consistently across both archives.

Each walk-forward window sets `train_from`, `train_to`, and `oos_to`. Its training interval ends where its out-of-sample interval begins. From the second window onward, `train_to` equals the previous window's `oos_to`, giving contiguous out-of-sample segments. The final `oos_to` equals `rules.holdout_from`. If you specify `rules.walk_forward.windows`, that count must agree with the declared window array. `recent_from` defines the start of recent development inside the overall development period.

The final interval belongs to the same experiment contract. Its net-profit feedback can reach the adaptive generator according to the declared selection policy. When designing a post-selection evaluation, reserve separate future history before preparing the experiment. This preserves an interval against which you can measure a frozen procedure. [Split and contract construction](tools/mvgp-prepare.c)

#### Configure validation rules

Use an optional `rules.rule_modes` object to assign `enabled`, `observe`, or `disabled` to individual criteria. Supply the associated threshold and settings for every enabled or observed rule. When the object is present, omitted criteria are disabled.

| Mode | Effect |
| --- | --- |
| `enabled` | A measured failure can block the candidate at that check. |
| `observe` | Records the criterion where the evaluator has coverage and leaves the acceptance decision to blocking rules. An observation can be inconclusive if the relevant replay data or coverage is missing. |
| `disabled` | Excludes the criterion from the configured rules for decision or observation. |

<details>
<summary><strong>Rule names by evaluation stage</strong></summary>

| Stage | Rule names |
| --- | --- |
| Local development | `local.annual_profit.<year>`, `local.annual_trades.<year>`, `local.max_drawdown` |
| Final historical interval | `final.holdout.net_profit`, `final.holdout.trades`, `final.holdout.max_drawdown` |
| Walk-forward | `final.walk_forward.positive_windows`, `final.walk_forward.aggregate.max_drawdown` |
| Stressed execution | `final.walk_forward.stress.net_profit`, `final.walk_forward.stress.max_drawdown` |
| Resampled trades | `final.monte_carlo.shuffle_drawdown`, `final.monte_carlo.block_bootstrap_drawdown` |

</details>

When selecting a threshold, check the units at the field level. Annual net-profit targets and stressed minimum net profit are integer cents. Drawdown and loss limits use percentages. `commission_per_side` is a fraction of executed notional, so each fill is charged on its own price and size. Spread and slippage use price points. A position's `min_bp`, `max_bp` and optional `reference_bp` specify basis points of equity at entry. Leverage constrains margin in the simulated account and is integral. These settings describe different quantities even when they share a numerical magnitude.

When comparing two experiments, keep copies of their policies and verify that any difference in pass rate is interpreted with the applicable rule set. Changing a threshold can change which candidates advance, which labels are observed, and how the model steers later generations.

The H1 signal schedule, M1 execution schedule, and native evaluator protocol are set by input preparation. Use bid OHLC and align window dates with periods that have enough market data for the strategy evaluator. Leave `rules.execution.require_mt5_parity` unset or `false` for the embedded evaluator.

```sh
make -C tools
./tools/mvgp-prepare /path/to/policy.json /path/to/minutes.csv /path/to/hours.csv ./inputs
```

Use a new destination directory for each preparation. Its parent directory must already exist. The output contains `contract.json` and two files named by their SHA-256 digest. Keep these files together. The generated contract references both digests by value and binds the executor, instrument, risk settings, time boundaries, and policy. The CSV and the operator's input JSON stay outside the service release files.

| Contract value | What it pins |
| --- | --- |
| `contract.generation` | The experiment generation assigned when the bundle was prepared. |
| `contract.experiment_manifest.manifest_digest` | The full experiment manifest, including the data, rules, split and selection policy. |
| `contract.experiment_manifest.evaluation_context_id` | The validation executor, policy and archive digests associated with reusable evidence. |
| `source.file_sha256` and `source.payload_sha256` | The complete M1 archive and its binary rows, respectively. |
| `contract.final_validation.hourly_sha256` | The complete H1 archive supplying the worker's signal bars. |

Preparing a new input directory creates a new generation and dataset identifier. A bundle prepared again from the same CSV files can have different complete archive hashes because the dataset identifier is part of each archive header. If you need to resume the same experiment, keep and reuse its original prepared input directory. The prepare tool checks timestamp alignment, precision, policy dates and matching H1 OHLC before publishing the directory. The center and workers check the resulting contract and archive inputs through their own loaders. [Bundle preparation](tools/mvgp-prepare.c)

> [!TIP]
> Record the project's Git revision alongside the policy JSON, source CSV files and prepared bundle. That gives you both the evaluation inputs and the application revision that processed them when comparing outputs later.

### 3. Install the command center

Create an independent token for each worker ID you plan to use. The supported IDs are `1` through `4`. Each token file contains one 64-character lowercase hexadecimal value. Keep the files outside the Git checkout and deliver each worker only its own token over a secure channel. The worker ID is part of its authentication identity and must correspond to the token registered on the center.

```sh
make -C install
install -d -m 0700 "$HOME/mvgp-keys"
(umask 077 && openssl rand -hex 32 > "$HOME/mvgp-keys/worker-1.token")
sudo ./install/mvgp-install center ./inputs 'CENTER_LISTEN_IPV4' 1 "$HOME/mvgp-keys/worker-1.token"
```

Replace `CENTER_LISTEN_IPV4` with an address on the command center that workers can reach. Add further ID and token-path pairs to the same command to register more workers. Each ID and each token value must be distinct. The first installation requires the listen address and at least one ID/token pair. Subsequent experiment activations reuse the installed listener configuration and registration. [Activate a new experiment](#activate-a-new-experiment)

The installer prepares a release containing the center binary, copied contract, archives and role configuration. It sets up the dedicated `mvgp-center` system account and enables its systemd service. The listeners share the configured IPv4 address. SQLite records live in persistent storage under `/var/lib/mvgp-center`, outside the active release. The running center serves the active contract and only the market files referenced by that contract. [Command center installation](install/mvgp-install.c) · [Config and active market resolution](center/center-config.c)

### 4. Install each worker

On each worker host, fetch the same repository revision as the command center. Transfer the worker's token to a file readable by the system administrator. Use the ID registered for that token.

```sh
sudo apt-get update
sudo apt-get install build-essential git libjson-c-dev libssl-dev zlib1g-dev
git clone https://github.com/Investments-RO/mvgp.git
cd mvgp
make -C install
sudo ./install/mvgp-install worker 'CENTER_IPV4' 1 /path/to/worker-1.token
```

Replace `CENTER_IPV4` with the command center's reachable address. The installer builds the worker and fetch utility, installs the worker supervisor, and starts `mvgp-worker.service`. The service fetches the active contract and archives before starting the first search. It keeps configuration and credentials in the installed release, verified market archives in its shared local archive cache, and each experiment's search artifacts in its own run directory. [Worker supervisor](worker/native/mvgp-supervisor.c)

<details>
<summary><strong>Worker compute settings</strong> · CPU quota and CUDA module</summary>

Add a percentage from `1` through `100` after the token path to limit worker compute usage. The installer sets a systemd CPU quota relative to all online logical processors. The value of `100` leaves the service at full capacity. Quotas apply to the worker service as a whole, including its native search and simulation threads.

Append `--cuda` to the same worker install command on a host with a compatible NVIDIA GPU, installed driver, and CUDA toolkit containing `nvcc`, `cuda.h`, and `nvml.h`. This builds a loadable accelerator module for that machine. The worker builds natively on each host and applies its configured compute limit to supported GPU work as well. The embedded evaluator still uses the active contract. [Worker build](worker/Makefile) · [GPU interface](worker/native/mvgp-gpu.c)

</details>

The setup is complete when the service has fetched the contract and archives and started the native worker. The systemd service can already be active while the supervisor waits for the center. Check the worker journal for the message that it is starting the native process for the active experiment, then inspect the center's worker status. [Operations](#operate-an-installation)

## Activate a new experiment

Prepare the new market files and policy on the operator machine, then place the resulting input directory on the command center host. From the application checkout on that host, run the installer with the center role and the prepared directory.

```sh
sudo ./install/mvgp-install center /path/to/new-inputs
```

This stages the new center release and activates its contract. The installer reads the IPv4 address, listener ports and registered worker tokens from the current configuration. It uses the existing persistent SQLite directory. Worker software and the worker configurations stay in place when the change is limited to market data or policy. Use an absolute path if you are invoking the installer from a different working directory. [Center installation](install/mvgp-install.c)

```mermaid
sequenceDiagram
    participant O as Operator
    participant C as Command center
    participant W as Worker supervisor
    participant N as Native search
    rect rgba(63, 184, 163, 0.14)
        O->>C: Install the prepared input directory
        C->>C: Stage the new contract and restart its listeners
        W->>C: Poll for the signed active contract
        C-->>W: Generation, manifest and market digests
    end
    rect rgba(121, 106, 222, 0.14)
        W->>W: Verify any matching archive in the local cache
        opt Archive is missing or its SHA-256 differs
            W->>C: Request the required archive by digest
            C-->>W: Authenticated archive response
            W->>W: Verify SHA-256 and publish it to the local cache
        end
        W->>C: Confirm the same contract is still active
        C-->>W: Signed confirmation of the active contract
    end
    rect rgba(89, 154, 226, 0.14)
        W->>N: Request a graceful stop of the old search
        W->>N: Start the search with its new contract and run state
        N->>C: Start reporting and rejoin the Hints Hub
    end
```

### How workers follow the center

1. **Open authenticated RPC.** On service startup and during search, the supervisor requests the active contract from the installed center address. It verifies the response under the worker's own key. Normal checks are separated by about 30 seconds. Large archive downloads can extend the time until the next check.
2. **Identify the experiment.** The supervisor reads its generation, manifest digest and both archive digests. When that generation and manifest are already running, search continues in the same run directory.
3. **Stage the market inputs.** An existing local archive may be reused when its complete file still matches the expected SHA-256. The supervisor fetches missing or mismatched archives by digest. A downloaded archive must pass integrity verification before it enters the local cache.
4. **Confirm before switching.** The supervisor asks the center for the active contract again after preparing the archives. If the center has changed experiments during the transfer, it retries on a subsequent poll. The next search only starts after the same generation, manifest and archive pair are confirmed.
5. **Switch the local process.** The supervisor signals the old search, waits for it to exit, and starts the native worker with the verified archives and the new run directory. The new process loads and verifies the contract and market data, resumes that specific experiment's local state if present, and reconnects to the center and Hints Hub.

Workers follow the same published contract independently. Their switch times depend on polling, archive downloads, and how long the old worker takes to stop. Check the generation reported by each registered worker before comparing its counters with other machines. A new center generation only accepts submissions for its active scope, so capture the final research exports you need from the current generation before switching. [Worker supervisor](worker/native/mvgp-supervisor.c) · [Center event handling](center/center-store.c)

> [!NOTE]
> A running search can continue locally while the center is temporarily unreachable or while the new inputs are being prepared. On a cold start, the supervisor waits for the center to confirm an active experiment even if previous market archives and contracts are still on disk.

### Upgrade the application code

Build the installer with `make -C install` from the new application revision on both roles. On the center, install the desired prepared directory using the existing center configuration. On each worker, rerun its worker install command with the same registered identity and desired compute settings. This installs the native supervisor and its systemd unit on existing workers. Later market and policy changes use the single command on the center. Keep the worker and center on compatible revisions before collecting results across the fleet.

## Operate an installation

| Action | Command |
| --- | --- |
| Read service state on the center | `sudo systemctl status mvgp-center.service` |
| Read service state on a worker | `sudo systemctl status mvgp-worker.service` |
| Read command center logs | `sudo journalctl -u mvgp-center.service -f` |
| Read worker logs | `sudo journalctl -u mvgp-worker.service -f` |
| Inspect worker activity | `sudo -u mvgp-center /opt/mvgp/center/current/mvgp-center status /opt/mvgp/center/current/config.json` |
| Export search counters | `sudo -u mvgp-center /opt/mvgp/center/current/mvgp-center counters /opt/mvgp/center/current/config.json` |
| Export archived results | `sudo -u mvgp-center /opt/mvgp/center/current/mvgp-center results /opt/mvgp/center/current/config.json` |
| Stop one role | `sudo systemctl stop mvgp-center.service` or `sudo systemctl stop mvgp-worker.service` |

### Installed files and state

| Location | Contents |
| --- | --- |
| `/opt/mvgp/center/current/` | Active center binary, contract, market files, JSON role configuration and private worker-token copies. |
| `/opt/mvgp/worker/current/` | Worker and fetch binaries, supervisor, worker configuration, token and compute settings. |
| `/var/lib/mvgp-center/center.sqlite3` | Persistent center database for worker reports, counters and archived strategies. |
| `/var/lib/mvgp-worker/market/<sha256>.bin` | Worker copies of verified archives. Files are keyed by complete archive SHA-256. |
| `/var/lib/mvgp-worker/<generation>-<manifest>/` | The selected contract and that experiment's worker-side search state, caches and outbox. |

The center's records are separate from the files that serve the current experiment. Preserve the SQLite database in a consistent backup along with the experiment's original bundle and, when needed, worker checkpoints. SQLite uses write-ahead logging. Use a consistent SQLite backup or back up the state with the center stopped so database and journal contents agree. Keep private token files in restricted storage and save the operator's contract inputs with the experiment evidence.

### Read status, counters and results

The center CLI prints one JSON object per line for the requested view, using the center's role configuration to select the experiment. A `status` object is a report sent by a worker and represents the worker's last received status in that view. Use the logs to distinguish a worker that has started the new native search from a supervisor still waiting for the center or the archives.

The `counters` view contains collected rule counters keyed by worker and rule. Read them with the experiment policy and interval. The worker reports different stages, including local development and final evaluation. A proposal, a local pass, a fresh evaluator admission and a central publication are different events. Use the corresponding eligible/observed population when interpreting stage yields.

The `results` view exports the first published record for each distinct strategy in that generation. Preserve the generation, application revision and contract alongside exported records, so executable identities, results and costs can be compared on their original terms. [Center archive and CLI queries](center/center-store.c)

### Troubleshoot deployment and input issues

| Observation | What to inspect |
| --- | --- |
| Worker starts but waits for an active contract | Check center service status, the installed IPv4 address, access to TCP `8667`, clock synchronization, and the matching ID/token registration. |
| Contract fetch succeeds and the worker keeps preparing archives | Check the worker journal, available space and the center's active input files. Archive download and validation can take longer than a poll interval. |
| Workers report different generations during an update | Check that the center installation activated the intended inputs. Then allow each worker to finish fetching and verifying the required archives and to shut down the previous native process. |
| Search runs but no peer offers are used | Check access to TCP `8666` and the center and worker logs. Offers also depend on eligible donor families, available receiver slots and evidence compatibility. |
| CSV preparation rejects a signal hour | Compare the H1 bar's opening time and OHLC with M1 for the same UTC hour. Check feed, symbol, UTC offset for that date, price precision and ordering across exported spans. |
| Preparation rejects policy dates | Compare the first and last M1 dates with `recent_from`, `rules.holdout_from`, `rules.through`, and the ordered development windows. |
| Final result counts are sparse | Inspect which configured gates candidates reach, how many observations are available, and whether repeated candidates are served from cache. A local pass does not guarantee fresh evaluation or final approval. |

### Record a reproducible experiment

- Save the original M1 and H1 inputs with the broker symbol and export boundaries, plus the normalized operator policy and prepared directory.
- Record the application revision and evaluation manifest. Save outputs by generation, worker and reporting interval when comparing search activity.
- For a selector study, record the opportunity, both choices, whether the executable matches, and both adjudicated outcomes. For a whole-search study, record the independent run and stopping budget.
- Use the same execution assumptions when comparing rules. Account for simulated costs, selection history, and the final check that each reported endpoint represents.
- For performance after selection, freeze the candidate roster and the evaluation procedure before using subsequent market data. Report outcomes for that subsequent period alongside how candidates were selected. [Prospective comparison protocol](protocol.md)

## Roadmap

**mvOrchestrate** is a planned AI layer for coordinating strategies discovered by mvGP. It will explore when to activate, keep running, or pause strategies drawn from the evaluated pool. [mvOrchestrate roadmap](docs/mvorchestrate/README.md)

## Research paper

**Model-Guided Variation in Genetic Programming**

*Selecting Trading-Rule Mutations with Gradient-Boosted Trees*

[Marian Vasile](https://marianvasile.com) · Working paper, version 1.2c

- [Download the paper (PDF)](https://github.com/Investments-RO/mvgp/releases/download/v2026.11.29/Model-Guided-Variation-in-Genetic-Programming.pdf)
- [Cite the preprint on Zenodo](https://doi.org/10.5281/zenodo.24658477)
- [Prospective comparison protocol](protocol.md)
- [Model roster and comparative research](docs/research/model-comparison.md)

The paper develops the mutation-selection design, criterion-level tree models, paired comparisons, and peer transfer evidence. Use the protocol to design a new study and the application documentation above to configure and operate its search. The released paper remains the reference for its observations and definitions.
