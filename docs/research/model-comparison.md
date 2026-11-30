# How mvGP compares six machine learning models

[README](../../README.md) · [mvXGB](../mvxgb/README.md) · [Working paper](../../README.md#research-paper)

**Each matchup gives two selectors the same trading-rule mutations.** mvGP's follow-up study compares boosted trees, recurrent networks, graph models, and tabular neural networks within the same genetic programming search.

[Matchups](#the-selectors) · [Live experiment](#from-a-common-mutation-menu-to-paper-trading) · [Offline study](#measure-prediction-quality-offline) · [Measurements](#read-the-measurements)

![The two models rank a shared mutation menu. The worker evaluates an identical choice once and compares distinct choices by their first paper-trading admission.](model-comparison-flow.svg)

The released **mvGP 1.2c** code includes mvXGB. The six-model tournament extends the working paper's design in a later research worker. [mvXGB implementation](../mvxgb/README.md) · [Original working paper](../../README.md#research-paper)

## The selectors

![Triangular schedule of all 15 head-to-head pairings between the six selectors, with separate marks for tree, neural and mixed matchups.](model-matchup-grid.svg)

| Research model | Approach | What it learns to rank |
| --- | --- | --- |
| **mvXGBoost**, called **mvXGB** in this repository | Histogram-based gradient boosting | Nonlinear interactions among features of proposed rules and their measured condition outcomes. |
| **mvCatBoost** | Symmetric boosted trees with ordered categorical statistics | Candidate features that include rule categories and their interactions. |
| **mvMLP** | Multilayer perceptron | Candidate features using a compact feed-forward network. |
| **mvGNN** | Graph neural network | Candidate rules using message passing among strategy components. |
| **mvTabM** | Tabular neural ensemble | Candidate features using multiple predictors with partially shared weights. |
| **mvLSTM** | Long short-term memory network | Candidate features through recurrent scoring. |

These are native mvGP selectors. They learn from measured rule outcomes and distances to policy thresholds. Their scores favor candidates expected to make progress on weak conditions while preserving conditions the parent already passes. The trading simulator still measures the actual rule outcomes.

## From a common mutation menu to paper trading

The six selectors make 15 possible matchups. Each model ranks the same eligible continuations of the same parent as its opponent. If both selectors choose an identical rule, that rule needs one evaluation. Each distinct pick keeps its own outcome.

A decisive pair requires a confirmed **first distinct admission to Paper Trading Live (PTL)** for one choice and a known outcome without first admission for the other. A shared admission is recorded separately. Pairs with two admissions, two known non-admissions, or a common pick contribute no directional win. Pending and unknown outcomes need their own counts.

## Measure prediction quality offline

An offline comparison predicts two quantities for each condition. **Brier error** measures predicted pass probabilities against observed pass or fail labels. **Mean absolute error (MAE)** measures predictions of the rule's normalized distance to its threshold. The constant references use the calibration pass prevalence and the training mean margin, respectively.

```mermaid
flowchart LR
    A["Split by strategy family"] --> B["Fit on training families"]
    B --> C["Calibrate probabilities and references"]
    C --> D["Select configurations on tuning families"]
    D --> E["Freeze choices and score held-out families"]
    E --> F["Check the frozen models on a later capture"]
    classDef input fill:#142604,stroke:#54b5a1,color:#e8fff9
    classDef fit fill:#ede6fd,stroke:#8a69c9,color:#302044
    classDef eval fill:#e9f5fe,stroke:#4284af,color:#163a50
    class A input
    class B,C,D fit
    class E,F eval
```

To compare architectures, select each model's configuration for each rule and prediction target on the tuning families. Score all six on the same held-out families. Report the average relative error reduction with equal weight per measured rule and show how many rules have known outcomes. A simulator can stop at an early condition, leaving later conditions unobserved.

A later capture can evaluate the frozen models on additional candidates after excluding related families from the earlier corpus. A paired interval can group contributions by family so correlated candidates do not count as independent evidence. These comparisons measure prediction error on historical rule evaluations.

## Read the measurements

| Measurement | Denominator | What it tells you |
| --- | --- | --- |
| Mean inference time per call | Timed model-scoring calls | The average scoring time for a mutation menu. |
| Mean inference time per candidate | Candidate scores across those calls | The scoring cost per menu entry, weighted by how many entries a call scored. |
| Pick agreement | Registered pairs for that matchup | How often two models send the same executable rule to evaluation. |
| Directional wins and shared admissions | Registered pairs, with decisive pairs shown separately | How often first PTL admission distinguishes the paired choices. |

For multiple workers, compute a weighted timing mean by dividing total timed nanoseconds by total calls or scored candidates. The timer covers model scoring. Preparing features, fitting the model, and simulating the strategies use additional time. Timed calls can precede a registered choice, so the inference and outcome denominators describe different work.

The worker assesses matchups in blocks of 64 decisive pairs using a two-sided exact binomial threshold of 1% divided by the enabled matchup count. A model leading against every rival receives three of four eligible guided slots. The fourth stays in comparison. This is an allocation rule for the adaptive search. Timing, sample sizes, agreement, and unresolved outcomes remain useful while admission evidence accumulates.

## What a comparison can establish

The original working paper paired tree-guided selection with an unscored baseline and measured development passes and fresh admissions to the historical final evaluator. The follow-up compares learned selectors with each other and measures first paper-trading admission. First admissions are deduplicated across the search, so comparisons describe the system's ability to discover additional eligible rules under its active policy.

A claim about end-to-end discovery speed requires a matched search budget that includes evaluation. A claim about market returns requires selecting strategies under a fixed procedure and evaluating them on an untouched interval with common costs and risk rules. Standalone XGBoost, external LSTM packages, AlphaGen, and AlphaQCM would require a common task and evaluation protocol for direct numerical comparison. [Prospective comparison protocol](../../protocol.md)
