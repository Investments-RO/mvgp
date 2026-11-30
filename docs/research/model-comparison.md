# How mvGP compares strategy selectors

[README](../../README.md) · [mvXGBoost](../mvxgboost/README.md) · [Working paper](../../README.md#research-paper)

**Each matchup gives two selectors the same trading-rule mutations.** The research worker compares boosted trees, recurrent and graph models, quantile predictors, and tabular neural networks within the same genetic programming search.

[Model roster](#the-selectors) · [Matchups](#from-a-common-mutation-menu-to-paper-trading) · [Offline study](#measure-prediction-quality-offline) · [Measurements](#read-the-measurements)

![The two models rank a shared mutation menu. The worker evaluates an identical choice once and compares distinct choices by their first paper-trading admission.](model-comparison-flow.svg)

The released **mvGP 1.2c** code includes mvXGBoost. The extended roster belongs to the research worker. [mvXGBoost implementation](../mvxgboost/README.md) · [Original working paper](../../README.md#research-paper)

## The selectors

![Sixteen mvGP research models grouped into six architecture families.](model-family-map.svg)

| Research model | Approach | Input or prediction mechanism |
| --- | --- | --- |
| **mvXGBoost** | Histogram gradient boosting | Learns nonlinear interactions among proposal features with boosted trees. |
| **mvCatBoost** | Symmetric boosted trees | Encodes categories in training order and models how they interact. |
| **mvLightGBM** | Leaf-wise histogram gradient boosting | Expands the leaf with the best eligible split gain within the configured depth and leaf limits. |
| **mvMLP** | Multilayer perceptron | Maps proposal features through a compact feed-forward network. |
| **mvGNN** | Graph neural network | Passes messages between strategy components. |
| **mvTabM** | Tabular neural ensemble | Combines predictions from networks with partially shared weights. |
| **mvLSTM** | Long short-term memory network | Uses recurrent scoring over proposal features. |
| **mvQRDQN** | Fixed-quantile estimator | Estimates the margin distribution at fixed quantile levels. |
| **mvIQN** | Implicit quantile network | Conditions margin predictions on queried quantile levels. |
| **mvMMoE** | Multi-gate mixture of experts | Uses learned gates to combine shared nonlinear experts. |
| **mvTabR** | Retrieval-augmented tabular predictor | Uses learned distances and labeled neighboring rows as context. |
| **mvFTTransformer** | Attention-based feature tokenizer | Encodes numerical values and missingness as tokens, then pools them with attention. |
| **mvNODE** | Neural oblivious decision ensemble | Learns differentiable trees that share a soft split across each depth. |
| **mvDCNv2** | Deep and cross network | Stacks low-rank feature crosses before the dense prediction stage. |
| **mvTabICLv2** | Pretrained tabular in-context learner | Loads the original TabICLv2 weights in C and adapts through labeled local examples in the input context. |
| **mvStrategyEncoder** | Encoder for executable strategy trees | Reads entry and exit trees, risk parameters, parent observations, and recorded mutations. |

The architecture papers describe the original methods that informed the research implementations. [MMoE](https://research.google/pubs/modeling-task-relationships-in-multi-task-learning-with-multi-gate-mixture-of-experts/) · [TabR](https://proceedings.iclr.cc/paper_files/paper/2024/hash/4ef594af0d9a519db8fb292452c461fa-Abstract-Conference.html) · [FT-Transformer](https://arxiv.org/abs/2106.11959) · [NODE](https://arxiv.org/abs/1909.06312) · [DCN V2](https://arxiv.org/abs/2008.13535) · [TabICLv2](https://proceedings.mlr.press/v306/qu26a.html)

The [sixteen-model benchmark](../xgboost-vs-all/README.md) scores the full roster on a common cohort with executable strategy trees. Its separate head-to-head analysis also compares mvLightGBM and mvXGBoost on a later cohort. The [eight-model follow-up](earlier-benchmarks.md#eight-model-follow-up) and the [six-model pilot](earlier-benchmarks.md#offline-model-benchmark) report results for their own cohorts.

### Strategy encoding and model weights

mvStrategyEncoder pretrains on training-family strategies by reconstructing masked node types and attributes. It then fits separate pass-probability and distance-to-threshold predictions for each condition. Comparing it with the other models requires held-out candidates with the executable trees available.

The research worker can also learn a weighted combination of predictions separately for each rule and each target. It fits nonnegative weights that sum to one on one set of families. A separate set of families determines whether the blend improves on its components. The blend combines predictions from the model roster.

## From a common mutation menu to paper trading

Each model ranks the same eligible continuations of the same parent as its opponent. If both selectors choose an identical rule, that rule needs one evaluation. Each distinct pick keeps its own outcome. The pair schedule depends on the enabled model set. The diagram shows the original six-selector design.

![Triangular schedule of the 15 possible head-to-head pairings in the original six-selector design.](model-matchup-grid.svg)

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

The six-model pilot selected configurations per rule and target on tuning families. The sixteen-model charts use the base configuration and one initialization per model. The separate budget analysis selects configurations on tuning families across two initializations and checks the selected comparisons on two held-out cohorts. The overall reduction gives equal weight to rules with a shared reference and complete predictions from every model. A simulator can stop at an early condition, leaving later conditions unobserved.

A later capture can evaluate the frozen models on additional candidates after excluding related families from the earlier corpus. A paired interval can group contributions by family so correlated candidates do not count as independent evidence. These comparisons measure prediction error on historical rule evaluations.

## Read the measurements

| Measurement | Denominator | What it tells you |
| --- | --- | --- |
| Mean inference time per call | Timed model-scoring calls | The average scoring time for a mutation menu. |
| Mean inference time per candidate | Candidate scores across those calls | The scoring cost per menu entry, weighted by how many entries a call scored. |
| Pick agreement | Registered pairs for that matchup | How often two models send the same executable rule to evaluation. |
| Directional wins and shared admissions | Registered pairs, with decisive pairs shown separately | How often first PTL admission distinguishes the paired choices. |

For multiple workers, compute a weighted timing mean by dividing total timed nanoseconds by total calls or scored candidates. The timer covers model scoring. Preparing features, fitting the model, and simulating the strategies use additional time. Timed calls can precede a registered choice, so the inference and outcome denominators describe different work.

The worker assesses matchups in blocks of 64 decisive pairs using a two-sided exact binomial threshold of 1% divided by the enabled matchup count. Timing, sample sizes, agreement, and unresolved outcomes remain useful while admission evidence accumulates.

## What a comparison can establish

The original working paper paired tree-guided selection with an unscored baseline and measured development passes and fresh admissions to the historical final evaluator. The follow-up compares learned selectors with each other and measures first paper-trading admission. First admissions are deduplicated across the search, so comparisons describe the system's ability to discover additional eligible rules under its active policy.

A claim about end-to-end discovery speed requires a matched search budget that includes evaluation. A claim about market returns requires selecting strategies under a fixed procedure and evaluating them on an untouched interval with common costs and risk rules. Standalone XGBoost, external LSTM packages, AlphaGen, and AlphaQCM would require a common task and evaluation protocol for direct numerical comparison. [Prospective comparison protocol](../../protocol.md)
