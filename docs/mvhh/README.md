# mvHH (Hints Hub)

| [README](../../README.md) | [Command Center](../../center/README.md) | [Worker](../../worker/README.md) | **mvHH (Hints Hub)** | [mvXGBoost](../mvxgboost/README.md) | [mvOrchestrate](../mvorchestrate/README.md) |
| :---: | :---: | :---: | :---: | :---: | :---: |

**Collaborative strategy search across a distributed backtesting fleet.** Each mvGP worker backtests its own population and can share an executable trading rule with its measured development results. Peers can mutate that rule and backtest the new candidate. They can also reuse the original observation when the executable, risk settings and historical inputs match and the evidence covers the required evaluation window. Each worker decides which offers to use.

[How exchange works](#how-exchange-works) · [Inside an offer](#inside-an-offer) · [Exact reuse](#exact-observation-reuse) · [Donor variation](#donor-variation) · [Experiment updates](#experiment-scope-and-updates) · [Pair measurements](#measure-the-value-of-peer-exchange) · [Operations](#operate-the-hints-hub)

## How exchange works

mvGP and mvHH act at different points in the search. The mvXGBoost tree models help a worker choose among potential edits. The Hints Hub gives it access to a starting rule found by another population or to a verified observation for that same rule. A local population can explore its own rule families and benefit from peer discoveries without synchronizing its parents, mutation proposals, model or checkpoints. [mvGP search overview](../../README.md#how-it-works) · [mvXGBoost tree booster](../mvxgboost/README.md)

```mermaid
flowchart TD
    Donor["Donor evaluates a local rule"] --> Qualify{"Eligible development evidence and enough family observations?"}
    Qualify -->|Yes| Offer["Send a bounded family representative"]
    Qualify -->|Keep searching| Donor
    Offer --> Relay["Center authenticates and routes the offer within its scope"]
    Relay --> Check{"Receiver can reconstruct the donor and has explored its family?"}
    Check -->|No| Local["Continue local search"]
    Check -->|Yes| Slot{"Available local comparator and peer slot?"}
    Slot -->|No| Local
    Slot -->|Yes| Mode{"Which action qualifies?"}
    Mode -->|Exact evidence matches| Reuse["Reuse the donor's development observation"]
    Mode -->|Donor improves the family baseline| Vary["Construct a child and replay it locally"]
    Mode -->|Neither| Local
    Reuse --> Pair["Record the peer and local eligibility outcomes together"]
    Vary --> Pair
    Pair --> Final["Apply normal selection and final evaluation rules"]
    classDef donor fill:#e0ecff,stroke:#285b9a,color:#162c4d;
    classDef relay fill:#f0e6ff,stroke:#7145a4,color:#3e275b;
    classDef decide fill:#fff2d7,stroke:#9b660f,color:#4a3211;
    classDef adopt fill:#d8f4ed,stroke:#217361,color:#163e35;
    classDef local fill:#eceff3,stroke:#526276,color:#253348;
    class Donor,Offer donor;
    class Relay relay;
    class Qualify,Check,Slot,Mode decide;
    class Reuse,Vary,Pair,Final adopt;
    class Local local;
```

| Participant | Responsibility |
| --- | --- |
| **Donor worker** | Measures a locally constructed candidate and considers it for sharing when its family, development evidence and offer spacing qualify. |
| **Command center** | Runs the authenticated Hints Hub listener, checks the session's experiment scope and routes offers to eligible peers. It tracks offer and transfer state. |
| **Receiving worker** | Reconstructs the executable, checks the local family and available search slots, and chooses the applicable action. It remains responsible for evaluating the rule under its own active contract. |
| **Embedded final evaluator** | Applies the configured historical gates if a candidate advances. A peer transfer supplies development evidence at the earlier search stage. |

The center hosts the authenticated relay as part of `mvgp-center.service`. Workers join after loading the active experiment and run historical replays in their local C backtesting engine. This gives researchers a way to explore trading-rule variants across machines and share exact backtest evidence for matching configurations. [Center Hints Hub listener](../../center/mgen-hints-main.c) · [Worker hint client](../../worker/native/mgen-hints.c)

## Inside an offer

The transport envelope is `hh-offer/2` with the role `development`. An offer refers to one donor. Its candidate identity, development observation and later transfer attempt are distinct. This lets the receiver verify a rule before deciding which evidence it can use.

| Part | Contents and interpretation |
| --- | --- |
| Offer identity | `offer_id` binds a donor strategy to its source, generation, routing scope and archive class. A transfer attempt identifies a separate receiver action. |
| Executable identity | `strategy_id` identifies the precise executable and its risk settings. The strategy descriptor carries entry and exit structure and direction. Executable material supplies the corresponding plan and risk configuration. |
| Evidence scope | `generation`, `scope` and `context` identify the experiment and evaluation context for the offered record. The context determines which rules and market inputs gave the record its meaning. |
| Development observation | `development` carries the periods that were measured, the coverage interval, completion and eligibility markers, and measured net profit, trade counts and drawdown. Observations are bound to the appropriate replay and ledger evidence. |
| Family comparison | `archive` distinguishes the eligible or frontier class in the protocol. `margin_cents` describes a measured margin used during selection. The native live mvGP sender considers locally eligible representatives for sharing. |
| Delivery and reuse metadata | The center supplies offer timing and expiry and can attach a reuse qualification, an exact-reuse witness and the context-bound `development_outcome`. The receiver checks these against its own strategy and contract. |

The `development` evidence has its own label definition. Its UTC interval has an inclusive start and an exclusive end. Per-period net profit is after costs and expressed in USD cents, activity is a count of closed trades, and drawdown is measured from an equity peak. Only the periods with observations contribute annual rows. A completeness marker concerns coverage of all requested development periods. [Worker offer encoding](../../worker/native/mgen-hints.c) · [Center delivery and evidence qualification](../../center/mgen-hints-archive.c)

### Family and executable identity

A family groups related rules by the type of their entry and exit rules and trade direction. Rules in the same family can use different indicator periods, thresholds or risk settings. The family answers where the local search has experience. The executable key answers which precise rule ran in the simulator. An evaluation key combines that executable identity with the evaluation context. This distinction lets workers exchange promising variants and gives exact observation reuse a stricter identity check. [Genome reconstruction](../../worker/native/mgen2-genome.c) · [Evaluator context and keys](../../worker/native/mgen-market-native.c)

### How the donor qualifies a representative

1. The donor accumulates family observations through local calendar evaluations. It counts an observation only when it has measured period evidence. The native representative path excludes candidates measured as part of an incoming hint attempt.
2. A candidate can be considered after the spacing threshold for that family, when its measured development outcome is eligible and drawdown is finite. The live worker uses its population-size threshold, `GP_POPULATION`, for family readiness and spacing.
3. The donor compares the candidate with its bounded family collection. The collection considers comparable observation coverage along with eligibility, net-profit margin, trading activity and drawdown. An existing representative can make a new offer redundant, while a complementary profile can add evidence for the same family.
4. Qualifying offers enter the sender's queue. Similar or repeated offers can be coalesced. A queued offer reaches a peer only when the relay has compatible membership and delivery capacity.

An eligible development record means the rule satisfied the measured development criteria under that contract. An annual profit margin measures observed net profit against the applicable minimum. The family can compare that margin alongside activity and risk shortfalls while preserving which periods were actually observed. A slot in the donor collection expresses local evidence and representativeness. The receiver still checks whether the same candidate adds anything useful to its own family. [Representative submission](../../worker/native/mgen2.c) · [Family collection](../../worker/native/mgen-gp-final.c)

## What the receiver checks

The receiver starts with the strategy descriptor and reconstructs it in its local grammar. It derives the family from that reconstructed genome and verifies that enough local candidates from that family have been evaluated. It recomputes the executable key and checks the advertised strategy identity. After identifying a compatible candidate, it asks whether any eligible action fits the present search opportunity. [Receiver checks](../../worker/native/mgen2.c)

The worker preserves protected offspring slots, including local comparisons that already have a reserved role. It keeps one native offspring as the local comparator and uses a separate available slot for the peer action. If offered work is pending, a candidate already exists, or both slots are unavailable, local evolution can continue without a completed peer comparison. [Search scheduling](../../worker/native/mgen2.c) · [Offer selection and leases](../../worker/native/mgen-hints.c)

### Exact observation reuse

Exact reuse can avoid replaying a development evaluation the fleet has already measured. It keeps the same executable and risk configuration. The sender and receiver must agree on the evaluation context, and the receiver compares the context-bound evaluation key it computes with the key attached to the offered outcome.

| Reuse check | Why it matters |
| --- | --- |
| Identical executable and risk settings | A changed rule or position sizing can produce a different sequence of fills. |
| Matching evaluation context and key | The measurement belongs to a specific policy, market input pair and evaluator. |
| Qualified offer and exact-reuse witness | The center associated the offer with eligible evidence for this receiver context. |
| Complete calendar and compatible observation mask | The requested development interval and its required annual periods are all covered. |
| Trade-ledger digest and acceptable drawdown | The worker requires the replay evidence and applies the contract's development drawdown condition. |

The worker reconstructs the comparison values from the supplied annual results and the thresholds in its contract. The imported label remains a previous observation for the donor executable. When the receiver already has calendar detail for that rule, this path considers variation instead of importing another measurement. An exact reuse can contribute a credited development outcome to a completed pair while saving an evaluation. [Exact calendar verification and import](../../worker/native/mgen2.c) · [Reuse qualification](../../center/mgen-hints-archive.c)

### Donor variation

Variation uses the donor genome as an input to native mutation. The receiver compares the donor with its local family baseline. Eligibility takes precedence. Within the same eligibility class, the donor must improve the measured margin when the receiver has a known baseline. A sufficiently explored family without a known baseline can still consider the offer. This permits a worker with a weaker local representative to benefit from a donor that would be redundant in another population.

The mutation must produce a valid candidate distinct from the donor. The worker checks duplicates and schedules the new rule for local historical simulation. A change to an exit period, for example, can change the first closing fill and the positions that follow it. The resulting child receives its own outcomes. The donor's observations help select the starting point. [Native mutation and reconstruction](../../worker/native/mgen2-genome.c) · [Worker variant scheduling](../../worker/native/mgen2.c)

<details>
<summary><strong>How the live selector orders compatible offers</strong></summary>

The live mvGP path limits transfer to exact reuse and donor variation. It considers only offers that satisfy the receiver's mode prerequisites. If both modes are available, it prioritizes qualified exact reuse. Among offers for the same action, eligibility has priority and then the greater monetary margin. Pending work is leased through the center. A selected offer and an admitted attempt are therefore separate from the recorded outcome. [Live offer selector](../../worker/native/mgen-hints.c)

</details>

> [!NOTE]
> A complete development pair tells you whether the peer and local choices passed development checks. Fresh evaluation, an approved final verdict and publication to the center each have their own criteria and counters.

## Experiment scope and updates

The relay authorizes a worker using its registered identity and the active experiment. The session declares the generation, policy and market signatures and the evaluation context. The routing scope also binds the active manifest, market semantics and development boundary. The scope answers which peers and offers belong together. The evaluation key answers whether one exact result applies to a particular executable in that scope. [Center authorization](../../center/mgen-hints-main.c)

```mermaid
sequenceDiagram
    participant D as Donor worker
    participant C as Command center and Hints Hub
    participant R as Receiving worker
    rect rgba(65,120,205,0.16)
        Note over D,R: Both workers load the current experiment
        D->>C: Authenticate and join the current routing scope
        R->>C: Authenticate with its own registered token
        C-->>R: Assign the authorized scope and session
    end
    rect rgba(125,75,176,0.16)
        D->>C: Submit an eligible family representative
        C-->>R: Deliver a scoped offer and applicable reuse metadata
        R->>C: Request a lease for the selected action
        C-->>R: Confirm the attempt when available
    end
    rect rgba(37,132,99,0.16)
        R->>R: Check identity and use exact evidence or replay a child
        R->>R: Compare development outcomes with the local candidate
        R->>C: Submit the corresponding attempt outcome
    end
```

The command center is the point of change for market data and evaluation policy. After preparing a new input bundle, the operator activates it on the center.

```sh
sudo ./install/mvgp-install center /path/to/new-inputs
```

The installer reuses the center's address and registered credentials. On rollout, the center restarts and the previous relay memberships expire with that service instance. Workers independently poll the signed active contract, prepare or reuse SHA-256-verified market archives and confirm that the same experiment is still active. The worker supervisor then stops the old search gracefully and starts the new one under its own generation and manifest directory. The new workers rejoin the hub automatically. An experiment update does not require re-entering worker credentials or running the installer on each worker again. [Activation and worker rollover](../../README.md#activate-a-new-experiment) · [Worker supervisor](../../worker/native/mvgp-supervisor.c)

Changing policy, market history or manifest changes which scope accepts offers and uses observations. A reconnect under a different scope clears the worker's in-memory donor and pending offer state for the old scope. Old evidence can remain useful when studying its original experiment but cannot enter the new exchange merely because a rule name or family matches. [Worker scope handling](../../worker/native/mgen-hints.c)

A running search can continue its local work during a temporary center outage. Peer exchange resumes when it can establish a valid session for the active experiment. On a cold start the supervisor waits for a signed active contract from the center, even if earlier archives are cached on disk. [Worker service lifecycle](../../worker/README.md)

## Measure the value of peer exchange

Track coverage as well as results. A scheduled opportunity can have no compatible donor, no available slots, a duplicate candidate or an incomplete evaluation. The completed-pair table describes the subset where each candidate has a development eligibility outcome. Its denominator differs from all opportunities scheduled by the worker.

| Stage | Question the count answers |
| --- | --- |
| Scheduled | How often did this search have a scheduled opportunity to consider a peer action? |
| Offers sent or received | How much exchange traffic reached the sender or receiver? |
| Offer selected and attempt started | How often was an operation started with a local comparator? |
| Completed pair | How often did both candidate actions produce enough evidence to resolve development eligibility? |
| Reused evaluation | How often did verified evidence supply a result without an identical new replay? |
| Final approval or publication | How many candidates met the later evaluator or archive criteria under the same experiment? |

For completed pairs the worker reports four mutually exclusive outcomes. Each cell counts a peer-guided candidate and its local comparator together.

| | Local eligible | Local ineligible |
| --- | --- | --- |
| **Peer eligible** | `both` | `guided_only` |
| **Peer ineligible** | `local_only` | `neither` |

Use the sum of the four cells as the number of completed pairs. The net development eligibility difference among completed pairs is `guided_only − local_only` divided by that sum. To measure how often the policy produces a peer-only result per scheduled opportunity, use the scheduled count as the denominator and disclose incomplete coverage. The two rates answer different questions and depend on the recorded scope and reporting period. Keep an explicit count of incomplete pairs when those records are available. [Pair reporting](../../worker/native/mgen-hints.c) · [Prospective comparison protocol](../../protocol.md#peer-guided-variation)

These metrics can describe the immediate effect of the receiver's selection policy. Variation and reuse have different interpretations. A variation pass records a new child outcome, while an exact reuse can record a credited pass and a saved replay for a known executable. If reporting by action, link attempts to their selected mode and preserve matching comparator outcomes. The combined pair counters alone do not split the joint table by action.

For a whole-search comparison, run independent matched seed blocks under the same grammar, policy, market intervals and budget. Vary whether peer exchange is available and record proposal opportunities, exact replays and elapsed time as separate resource measures. Match the initial populations and deduplication state. A whole-run result captures changes to the search population over time, including which ideas the model sees later. For a market-performance study, freeze the selected strategies and evaluation procedure before using a distinct subsequent interval. [Research protocol](../../protocol.md) · [Working paper](../../README.md#research-paper)

## Operate the Hints Hub

Use the standard [center installation](../../center/README.md) and [worker installation](../../worker/README.md). On first setup, give each worker its registered ID, token file and the reachable center address. The same identity gives it access to contract RPC and the peer relay. Allow workers to reach TCP `8667` for contract, archives and telemetry, and TCP `8666` for Hints Hub sessions. Use a private network or VPN for the authenticated TCP transport. Cooperation requires overlapping worker activity in the same scope. A single worker still runs its native search.

> [!TIP]
> Start diagnosing missing peer activity with the worker's current generation and its `hints_hub` status. A healthy connection can have no ready recipients or no offers that qualify at a particular instant.

From the center host, inspect the latest reports.

```sh
sudo -u mvgp-center /opt/mvgp/center/current/mvgp-center status \
  /opt/mvgp/center/current/config.json
```

The worker report includes `hints_hub`. Read it alongside the reported generation and the status capture time. The report contains transport and search counters that can change at different points in one transfer.

| Report field | What to look for |
| --- | --- |
| `connected`, `ready_peers` | Whether this worker has a cooperating session and whether the relay sees currently eligible delivery paths. |
| `sent`, `received`, `coalesced` | Activity in the offer path, including offers combined before transmission. |
| `scheduled`, `offline_polls`, `empty_polls` | How many opportunities were scheduled and whether checks happened without a connection or without an available donor. |
| `no_slot`, `pending_lease_polls`, `lease_request_errors` | Where the path is waiting for the schedule or relay reservation. |
| `pairs.started`, `pairs.both`, `pairs.guided_only`, `pairs.local_only`, `pairs.neither` | Separate counts for started attempts and resolved joint development outcomes. |
| `evaluations_saved`, `guided_local_records` | Reuse and peer-guided local record signals that describe different effects of exchange. |
| `run_id`, `counter_epoch` | Scope and reporting epoch markers. Keep them with exported observations before comparing counter changes. |

For logs on the respective hosts, use the service journals.

```sh
sudo journalctl -u mvgp-center.service -f
sudo journalctl -u mvgp-worker.service -f
```

<details>
<summary><strong>Troubleshooting</strong> · connection, offers and experiment changes</summary>

| Observation | Investigate |
| --- | --- |
| No worker status yet | Confirm the center and worker services are running. Check the worker journal for active contract and archive preparation. Check TCP `8667`, the registered token, and host time synchronization. |
| Search reports normally but the hub is disconnected | Verify TCP `8666` over the same trusted network, the worker's registration, and the center's Hints Hub listener. Confirm the worker has loaded the current experiment. |
| Connected with no ready peers | Check that another registered worker is active in the same experiment. Delivery readiness can also vary while peers are processing pending offers. |
| Offers arrive but pairs stay sparse | Examine slot availability, family readiness, expiry, cache duplicates and lease counters. A donor that fails the receiver's eligibility or margin checks can be skipped even in a well-connected fleet. |
| Variation is available but exact reuse rarely qualifies | Check exact executable identity, risk settings, the evaluation key, calendar coverage and ledger evidence. The receiver may already hold a local measurement. |
| Workers are at different phases of an update | Verify the new contract on the center. Give workers time to prepare archives and close the previous search. Read reports for the new generation before pooling counters. |
| Archived results do not track peer-pair counts | Follow development observations and final publication as separate stages. A completed pair can resolve with neither candidate eligible. An eligible candidate still goes through the relevant downstream gates. |

</details>

Save the contract, application revision, reporting window and counter epoch with any exported Hints Hub measurements. A center deployment can preserve stored outcomes across experiment changes. Retain the corresponding scope information so later analysis joins records only where their evaluation policies and inputs agree. [Center operations](../../center/README.md) · [Worker operations](../../worker/README.md)

## Source map

| Topic | Source |
| --- | --- |
| Shared contract and active experiment | [Center configuration](../../center/center-config.c) · [Worker supervisor](../../worker/native/mvgp-supervisor.c) |
| Authenticated peer sessions and routing scope | [Hints Hub listener](../../center/mgen-hints-main.c) · [Relay core](../../center/mgen-hints-core.c) · [Native wire format](../../worker/native/mgen-hints-wire.h) |
| Offer retention, qualification and delivery | [Hints archive](../../center/mgen-hints-archive.c) |
| Worker offer construction, action selection and counters | [Hints client](../../worker/native/mgen-hints.c) |
| Local families, donor reconstruction and comparison | [Search and calendar checks](../../worker/native/mgen2.c) · [Rule reconstruction](../../worker/native/mgen2-genome.c) · [Family representatives](../../worker/native/mgen-gp-final.c) |
| Research definitions and paired study design | [Working paper 1.2c](https://doi.org/10.5281/zenodo.24658477) · [Prospective comparison protocol](../../protocol.md#peer-guided-variation) |
