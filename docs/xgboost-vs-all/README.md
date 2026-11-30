# XGBoost vs All

| [README](../../README.md) | [Command Center](../../center/README.md) | [Worker](../../worker/README.md) | [mvHH (Hints Hub)](../mvhh/README.md) | [mvXGBoost](../mvxgboost/README.md) | [mvOrchestrate](../mvorchestrate/README.md) | **XGBoost vs All** |
| :---: | :---: | :---: | :---: | :---: | :---: | :---: |

[Overall results](#overall-prediction-error) · [mvLightGBM head-to-head](#mvlightgbm-vs-mvxgboost-on-two-cohorts) · [Accuracy and cost](#predictive-quality-and-inference-cost) · [Inference speed](#inference-speed-across-all-16-models) · [Brier by rule](#pass-probability-by-rule) · [MAE by rule](#distance-to-the-threshold-by-rule) · [Model roster](#model-comparison-roster) · [Earlier offline studies](../research/earlier-benchmarks.md)

The **30 November 2026** offline benchmark evaluated 16 strategy selectors against the same **789 held-out candidates from 644 strategy families**. The frozen corpus contained **7,402 candidates from 5,133 families**. Every candidate had an executable strategy tree. The development partitions contained 4,800 training, 845 calibration, and 968 tuning candidates. Strategy families stayed within a single partition.

**mvLightGBM led both prediction metrics**, reducing Brier error by **65.01%** and MAE by **69.98%** against their constant references. **mvXGBoost** reduced Brier error by **59.81%** and MAE by **65.31%**. It scored each candidate in **14.39 µs** on average, compared with **25.77 µs** for mvLightGBM. **mvCatBoost** recorded the shortest mean scoring time at **8.52 µs**.

## mvLightGBM vs mvXGBoost on two cohorts

The research worker ran **70 fits across 16 models and two seeds**. It selected a configuration for each rule and prediction target using tuning data, then compared the selected models with tuning-selected mvXGBoost on the primary set (**789 candidates from 644 families**) and a later set of previously unseen families (**962 candidates from 727 families**).

mvLightGBM had a confirmed lower error than tuning-selected mvXGBoost on **5 of 10 Brier criteria** and **7 of 11 MAE criteria**. Confirmation required lower error across both seeds and both cohorts, plus a positive lower bound for each family-clustered 95% confidence interval in the replication cohort. These intervals are per criterion.

| CPU scoring on the 789 primary candidates | mvLightGBM | mvXGBoost |
| --- | ---: | ---: |
| Base configuration | 24.83–27.47 µs/candidate | 12.30–17.10 µs/candidate |
| Expanded configuration | 52.33–54.64 µs/candidate | 25.66–32.49 µs/candidate |

Each range shows the two observed scoring times for that model and configuration. The charts below compare all 16 models using the base configuration on the primary cohort with seed 7087.

## Overall prediction error

![Brier and MAE error reductions for all 16 models. Longer bars indicate greater reductions against the respective constant reference.](../research/sixteen-model-macro.png)

| Model | Brier error reduction ↑ | MAE reduction ↑ | Mean scoring time (µs/candidate) ↓ |
| --- | ---: | ---: | ---: |
| **mvLightGBM** | **65.01%** | **69.98%** | 25.77 |
| **mvXGBoost** | 59.81% | 65.31% | 14.39 |
| mvCatBoost | 57.76% | 62.48% | **8.52** |
| mvMLP | 44.42% | 54.96% | 66.49 |
| mvDCNv2 | 41.47% | 63.65% | 136.22 |
| mvStrategyEncoder | 41.38% | 65.85% | 452.79 |
| mvTabM | 40.85% | 59.31% | 267.23 |
| mvIQN | 40.80% | 62.05% | 70.17 |
| mvQRDQN | 40.80% | 57.02% | 89.20 |
| mvTabR | 37.80% | 56.80% | 122.90 |
| mvLSTM | 36.96% | 60.07% | 378.44 |
| mvGNN | 35.54% | 51.55% | 245.25 |
| mvFTTransformer | 32.12% | 60.33% | 234.18 |
| mvMMoE | 31.88% | 59.00% | 76.70 |
| mvTabICLv2 | 25.95% | 52.06% | 494,627.61 |
| mvNODE | 24.49% | 55.52% | 134.35 |

Scoring time is the mean wall-clock time per candidate across the 789 held-out candidates, measured in one scoring pass per model. The same CPU and native executable scored all models serially. The timing covers prediction only. mvTabICLv2 uses the official pretrained TabICLv2 weights and labeled examples as context.

## Predictive quality and inference cost

![All 16 models compared by Brier error reduction and mean scoring time on the same 789 candidates. Each point matches its table row by color, shape, and number. Faster models are farther left on the logarithmic scale. Greater error reductions are higher.](../research/sixteen-model-quality-vs-cost.png)

## Inference speed across all 16 models

![All 16 models ranked by mean scoring time per candidate on a logarithmic scale. Lower is faster.](../research/sixteen-model-inference-speed.png)

## Pass probability by rule

![Brier error reduction for all 16 models by rule. Violet marks lower scores and yellow marks higher scores. Zero matches the reference. The 2025 profit rule has an unavailable probability score.](../research/sixteen-model-brier-by-rule.png)

**Why Net profit 2025 is marked N/A.** All 539 candidates with an observed verdict fell below the profit threshold. The study fitted no pass-probability model for this criterion, so there were no probabilities to score with Brier. All 16 models predicted the distance to the threshold for those same 539 observations, which appear in the MAE chart below.

## Distance to the threshold by rule

![MAE reduction for all 16 models by rule, on the same percent scale as the Brier heatmap. Violet marks lower scores and yellow marks higher scores.](../research/sixteen-model-mae-by-rule.png)

**Read the scale.** Yellow marks higher scores and violet marks lower scores. **+50%** means the model cut the reference error in half. **0%** matches the reference, and **negative values** indicate higher error. Gray cells marked **N/A** have no comparable score.

All 16 models had full coverage on the common set for each metric. Brier uses **5,813 pass or fail labels across 10 rules**, with the pass rate in calibration as its reference. MAE uses **6,102 exact margins across 11 rules**, with the mean training margin as its reference. The eight final-stage rules had no observed labels in this cohort. Both averages give their eligible rules equal weight.

The charted cohort used a single family-hash shard, one initialization per model (seed 7087), and the base training configurations. The order reports observed offline prediction error on this cohort. [Model inputs and offline methodology](../research/model-comparison.md#measure-prediction-quality-offline)

## Model comparison roster

The research worker compares three boosted-tree models, including **mvLightGBM**. It also compares **mvStrategyEncoder**, which learns a representation from the executable strategy trees and then predicts rule outcomes.

![Sixteen mvGP research models grouped into six architecture families, including mvLightGBM among the boosted trees.](../research/model-family-map.svg)

[How each selector works](../research/model-comparison.md#the-selectors) · [Strategy encoding and model weights](../research/model-comparison.md#strategy-encoding-and-model-weights)

## Worker matchup process

[![Open the comparison study. Two selectors rank the same mutation menu, then the worker evaluates their chosen trading rules.](../research/model-comparison-flow.svg)](../research/model-comparison.md)
