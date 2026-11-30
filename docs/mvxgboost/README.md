# mvXGBoost

| [README](../../README.md) | [Command Center](../../center/README.md) | [Worker](../../worker/README.md) | [mvHH (Hints Hub)](../mvhh/README.md) | **mvXGBoost** | [mvOrchestrate](../mvorchestrate/README.md) | [XGBoost vs All](../xgboost-vs-all/README.md) |
| :---: | :---: | :---: | :---: | :---: | :---: | :---: |

**Histogram gradient boosting for trading strategy optimization.** The native C implementation learns from historical backtests and ranks proposed edits to executable trading rules, directing simulation effort toward promising candidates. Genetic programming generates the edits, and the exact backtester applies the experiment's acceptance rules.

[Data and targets](#data-and-targets) · [Training objective](#histogram-training-and-inference) · [Validation](#from-a-fit-to-guidance) · [Runtime and state](#runtime-and-state) · [Compatibility API](#xgboost-c-compatibility-subset) · [Interpretation](#interpret-the-evidence)

## Where mvXGBoost fits

```mermaid
flowchart LR
    G["Genetic program generates eligible edits"]
    X["Features from parent, proposed edit, and measured parent outcomes"]
    M["Promoted mvXGBoost model ranks edits"]
    S["Worker simulates selected candidates"]
    O["Known outcomes and exact criterion margins"]
    F["Partition observations by parent family"]
    T["Fit histogram trees and validate targets"]
    P{"Paired search comparison supports promotion?"}
    G --> X --> M --> S --> O --> F --> T --> P
    P -->|Yes| M
    P -->|Retain current selector| G
    classDef search fill:#eaf2ff,stroke:#3d6497,color:#183650
    classDef model fill:#e4f5ed,stroke:#2e765d,color:#173f32
    classDef decision fill:#fff2d9,stroke:#a1671b,color:#503505
    class G,X,S search
    class M,O,F,T model
    class P decision
```

The worker records the features available when it proposes a mutation and associates the eventual backtest outcome with that edit and its parent family. The boosted trees can rank candidates for development replay or guide changes to a rule that falls short of a profit, trading activity or drawdown threshold. Validated criterion models provide calibrated pass probabilities and estimated margins, while the simulator determines whether each candidate advances. [Search integration](../../worker/native/mgen2.c) · [Learning orchestration](../../worker/native/mvgp-learning.c)

## Data and targets

Each observation is a proposal feature row paired with an outcome recorded by the worker. The row is a description of the search decision. This interface supplies dense numerical rows to the trees.

| Feature group | Examples |
| --- | --- |
| Parent behavior | Development profit margin, activity coverage, drawdown, profit, complexity, and worst observed annual profit. |
| Genome and risk settings | Direction, filter, stop and target settings, risk basis points, and entry and exit rule descriptors. |
| Mutation and structural context | Mutation scale, edited field, before and after values, affected rule, and nearby tree operators and depth. |
| Criterion context | Parent criterion margins when known and flags identifying active conditions. |

Aggregate models consume the 37 base features. Criterion models consume those base features and two 41-field groups for margins and activation, for 119 columns in total. Training masks the final-stage margin and activation columns for the criterion heads. A parent measurement feature and the candidate's target outcome refer to different objects. [Proposal feature construction](../../worker/native/mgen2.c) · [Feature layout](../../worker/native/mvgp-prediction.h) · [Fit input handling](../../worker/native/mvgp-prediction.c)

### Outcome labels

| Target | Training evidence | Model output |
| --- | --- | --- |
| Local development passage | A known outcome from the worker's development checks. | Relative score for an aggregate local-pass selector. |
| Final approval | A known outcome from the applied final policy. | Relative score for an aggregate final-pass selector. |
| Criterion passage | A recorded pass or failure for an individual condition. | Calibrated probability when the head passes validation. |
| Criterion margin | An exact observed numerical margin for an individual condition. | Estimated normalized distance from the criterion boundary when the head passes validation. |

Criterion slots cover yearly development profit and activity, local drawdown, walk-forward and stress checks, Monte Carlo drawdown, and holdout profit, activity, and drawdown. The contract determines which conditions apply. Margin heads bound their training targets and returned normalized margins to the interval from `-4` to `4`. The aggregate scores have no automatic interpretation as probabilities. [Criterion definitions](../../worker/native/mvgp-prediction.h) · [Head implementations](../../worker/native/mvgp-prediction.c)

### Missing features and unknown outcomes

- Missing feature values are represented by `NaN`. The quantizer computes cuts from finite measurements and assigns missing inputs to a dedicated histogram slot. Each split can learn where missing inputs should go.
- The outcome vector separately tracks active conditions, known pass or fail labels, passing conditions, and exact margin measurements. A head uses only rows with the corresponding observed target.
- A candidate can stop at an early gate. Later conditions can remain unknown for that attempt. Keep those observations out of the denominator for the unreached condition.
- Prediction output uses separate masks for available probabilities and margins. A condition earns its own prediction head through validation, even when other heads are ready.

[Quantization and routing](../../worker/native/mvgp-boost.c) · [Outcome and prediction masks](../../worker/native/mvgp-prediction.h)

## Histogram training and inference

mvXGBoost fits shallow regression trees sequentially under squared error. For a row with target $y_i$ and current prediction $\hat y_i$, the gradient is $g_i = \hat y_i - y_i$ and the Hessian is one. The implementation represents the Hessian sum as the count of rows at a node, $n$. Let $G$ be the sum of gradients, $\lambda$ the L2 coefficient, and $\eta$ the learning rate.

| Quantity | Expression |
| --- | --- |
| Regularized node score | $G^2 / (n + \lambda)$ |
| Split improvement | Left score plus right score minus the parent score |
| Leaf contribution | $-\eta G / (n + \lambda)$ |
| Ensemble prediction | Base score plus the current contribution from each selected tree |

The initial base score is the training-label mean unless a fixed base score is supplied. The aggregate binary targets use numeric labels of zero and one with the same squared-error objective. The condition probability calibration is applied after the booster yields a raw score.

1. **Choose feature cut points.** For each feature, sort the finite training values and form quantile-based cuts. Preserve distinct thresholds within the configured bin budget. The worker retains a bin index for each training value.
2. **Build node histograms.** Accumulate row counts and gradients per feature and bin for the rows assigned to the node. Keep the missing slot separate.
3. **Find a regularized split.** Scan possible thresholds and applicable missing directions. A split must give each child its minimum row count and improve the regularized node score.
4. **Fit and shrink the leaves.** Grow a tree within its depth limit. Each leaf contributes a regularized gradient step scaled by the learning rate.
5. **Update the row predictions.** Add the new tree's output before computing gradients for the next round. Inference follows the saved thresholds and missing directions on the original feature values and sums the selected tree outputs.

The native implementation has explicit bounds of 262,144 rows, 128 features, 64 rounds, depth eight, and 255 finite bins. The worker selects smaller or target-specific fitting configurations where appropriate. These are implementation limits and fitting parameters. [Booster implementation](../../worker/native/mvgp-boost.c) · [Model types and bounds](../../worker/native/mvgp-boost.h)

| Worker fitting profile | Rounds | Maximum depth | Finite bins | Minimum child rows | Learning rate | L2 coefficient |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Aggregate local or final outcome | 64 | 4 | 64 | 16 | 0.05 | 1 |
| Individual criterion head | 32 | 3 | 32 | 8 | 0.10 | 1 |

[Aggregate fitting parameters](../../worker/native/mvgp-learning.c) · [Criterion fitting parameters](../../worker/native/mvgp-prediction.c)

## From a fit to guidance

### Partition by parent family

The worker deterministically assigns each parent family to one fold. It screens parent and candidate identities for cross-fold conflicts and deduplicates observations for each target. The three folds are used for fitting, promotion or calibration checks, and separate confidence or validation measurements. This design keeps related proposals from casually appearing on both sides of a check. It partitions strategy observations under the experiment's market history.

Criterion fitting limits each training sample to 8,192 rows. When sampling is needed, it apportions rows across represented direction and entry classes and keeps minimum class evidence for pass and fail labels when available. The code requires minimum sample sizes and evidence coverage before exposing a model. [Fold assignment and deduplication](../../worker/native/mvgp-learning.c) · [Criterion fit sampling](../../worker/native/mvgp-prediction.c)

### Validate the criterion heads

The probability head fits a score from known outcomes on the training fold. The calibration fold maps ordered score groups to estimated pass frequencies. It pools adjacent groups when needed to keep the mapping monotonic and smooths the pass fraction for each group. On the separate validation fold the head must improve Brier loss by more than one percent relative to the calibration-fold base pass rate and keep the binned calibration error at or below `0.15`.

The margin head uses exact margins from the fitting fold. It compares validation predictions with the training-mean reference. A usable head must improve mean squared error by more than one percent, also improve mean absolute error, and have a non-degenerate reference error. These thresholds govern the release of a head for inference. [Calibration and validation code](../../worker/native/mvgp-prediction.c)

For scoring, the criterion model combines available predictions into an estimate of distance from eligibility. The worst predicted deficit has the largest weight. The score also accounts for average deficit, preserving conditions the parent already clears, and small positive surpluses. A higher score means a candidate is ranked closer to clearing the available conditions. It does not change the evaluator's thresholds.

### Compare challengers in the search

Aggregate models must first demonstrate selection lift among the highest-scored fifth of the promotion fold relative to the fold's base pass rate. The promotion check accounts for ties at the ranking boundary. The confidence fold is measured separately. A fitted candidate that clears its preliminary checks still has to earn a place in live selection.

The worker holds paired comparisons on separate broad, medium, and fine mutation lanes. A pair compares the challenger choice with the control choice from an eligible menu. When both choices identify the same candidate, its exact outcome can count in both arms. The promotion decision uses measured local or final passes for aggregate targets. A criterion challenger can also advance on sufficiently decisive measured criterion progress when final passes tie and local passes are preserved. The worker retains the current selector when a challenger fails the applicable test. [Lane and challenger logic](../../worker/native/mvgp-learning.c) · [Candidate choice and paired outcomes](../../worker/native/mgen2.c)

The broad lane also has a distinct evaluation of a low-score filter. Its code observes a calibrated score cutoff and compares alternatives using measured work and outcomes before activating filtering. Keep its state separate when interpreting the model-promotion report. [Broad-lane calibration and comparison](../../worker/native/mvgp-learning.c)

## Runtime and state

mvXGBoost is compiled and linked into `mvgp` by the normal worker build. It runs in the worker process. The worker starts a background learning thread that fits models from a snapshot of buffered observations while the search continues. The command center receives worker status and archived outcomes. Each worker keeps its proposal-learning model and observations on its own host.

```sh
make -C worker
```

The standard worker installer builds and starts the application. A CPU installation includes the native booster without an upstream XGBoost installation. The optional worker CUDA module provides hooks for histogram accumulation and batch scoring when available. Follow the worker guide for accelerator setup and read the backend reported by that worker for its active fit. [Worker installation](../../worker/README.md) · [Worker build](../../worker/Makefile) · [Accelerator interface](../../worker/native/mvgp-gpu.c)

| Runtime item | Where to find it |
| --- | --- |
| Run directory | `/var/lib/mvgp-worker/<generation>-<manifest>/` in a standard installation. |
| Learning checkpoint | `proposal-learning-local.bin` in that run directory. It carries compatible model, training, and comparison state. |
| Supplemental outcomes | `proposal-learning-local.bin.positives` when pending outcomes have been saved ahead of checkpoint consolidation. |
| Local metrics | `metrics.json` in the run directory. |
| Reported status | The command center's `status` view includes proposal training state, confidence, model comparison, and condition-head fields when the worker reports them. |

Checkpoint restoration checks the generation and evaluation context, along with the serialized model structure. When backing up a running experiment, preserve the worker's run directory with its contract and matched archives. Previous runs remain separate when the supervisor starts a new generation or manifest. The checkpoint stores native worker state and has its own format. [Checkpoint reader and writer](../../worker/native/mvgp-learning-checkpoint.inc) · [Worker supervisor](../../worker/native/mvgp-supervisor.c) · [Read command center reports](../../center/README.md#read-the-reports)

## XGBoost C compatibility subset

The repository includes a focused adapter with declarations from the XGBoost 3.4.2 C API. The adapter calls the native mvXGBoost implementation and covers dense, single-output histogram regression.

| Area | Supported surface |
| --- | --- |
| Matrix lifecycle | Dense row-major float input through `XGDMatrixCreateFromMat`, an explicit missing-value sentinel, and handle release. |
| Matrix information | Float `label` metadata, row and column counts, and number of non-missing elements. |
| Booster lifecycle | Create a booster, set supported parameters, append one tree through `XGBoosterUpdateOneIter`, query tree rounds and feature count, and release the handle. |
| Configuration | `eta` or `learning_rate`, `lambda` or `reg_lambda`, `min_child_weight`, `max_depth`, `max_bin`, and pre-fit base-score controls. The implemented profile uses `gbtree`, `reg:squarederror`, CPU, and histogram trees. |
| Prediction | Standard and margin predictions for dense matrices through `XGBoosterPredict` and `XGBoosterPredictFromDMatrix`, with supported tree-range and shape options. |
| Errors | `XGBGetLastError` reports the adapter error for the calling thread. |

The exported names define the supported call surface. Model training, binning, constraints, and checkpoint serialization follow this repository's implementation. Sparse matrices, additional objectives, upstream model import and export, and external XGBoost runtime integration are outside this interface. Callers should consult the adapter for accepted parameter values and prediction shapes. [Compatibility declarations](../../worker/native/xgboost-c-api.h) · [Adapter implementation](../../worker/native/xgboost-c-api.c) · [XGBoost license](../../worker/native/LICENSE.xgboost)

## Interpret the evidence

**Read model readiness by target.** A worker can collect data before it has sufficient evidence to fit a head. A reported head can be a diagnostic or a challenger. Check the prediction masks, backend, live comparison state, and sample counts when reading a report. Compare workers using the same generation and evaluation policy.

**Use probabilities in their measured population.** A criterion probability reflects observed labels for the corresponding check on the worker's proposal population. Later conditions can have less coverage because the evaluator may stop earlier. Changes to policy, candidate distribution, or market data can change how well a head applies.

**Keep search evidence distinct from market evidence.** Validation and promotion ask whether a model ranks candidate choices under the current experiment. Independent search comparisons need matched budgets and a protocol for separating repeated evaluations. Subsequent performance needs a market interval that did not influence candidate selection. [Research protocol](../../protocol.md) · [Paper and citation](../../README.md#research-paper)

The research worker pairs **mvXGBoost** with other selectors. Each matchup compares two ranked choices from the same parent, with first paper-trading admission as the downstream outcome. [Model roster and comparison methodology](../research/model-comparison.md)

### Source map

- [Native trees, histogram splitting, training, and prediction](../../worker/native/mvgp-boost.c)
- [Criterion targets, calibration, validation, and scoring](../../worker/native/mvgp-prediction.c)
- [Observation folds, background learning, and lane promotion](../../worker/native/mvgp-learning.c)
- [Candidate feature construction and measured outcome routing](../../worker/native/mgen2.c)
- [Learning checkpoint format](../../worker/native/mvgp-learning-checkpoint.inc)
- [Supported C compatibility declarations](../../worker/native/xgboost-c-api.h)
