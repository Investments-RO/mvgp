# XGBoost vs All

| [README](../../README.md) | [Command Center](../../center/README.md) | [Worker](../../worker/README.md) | [mvHH (Hints Hub)](../mvhh/README.md) | [mvXGBoost](../mvxgboost/README.md) | [mvOrchestrate](../mvorchestrate/README.md) | **XGBoost vs All** |
| :---: | :---: | :---: | :---: | :---: | :---: | :---: |

[Overall results](#overall-prediction-error) · [Accuracy and cost](#predictive-quality-and-inference-cost) · [Inference speed](#inference-speed-across-all-15-models) · [Brier by rule](#pass-probability-by-rule) · [MAE by rule](#distance-to-the-threshold-by-rule) · [Model roster](#model-comparison-roster) · [Earlier offline studies](../research/earlier-benchmarks.md)

![mvXGBoost in the 15-model offline benchmark. Brier error reduction of 59.81% and MAE reduction of 65.31% relative to constant references. Mean scoring time of 13.66 microseconds per candidate.](../figures/mvxgboost-results-strip.svg)

The **30 November 2026** offline benchmark evaluated 15 strategy selectors against the same **789 held-out candidates from 644 strategy families**. The frozen corpus contained **7,402 candidates from 5,133 families**. Every candidate had an executable strategy tree. The development partitions contained 4,800 training, 845 calibration, and 968 tuning candidates. Strategy families stayed within a single partition.

**mvXGBoost led on pass probability** with **59.81% lower Brier error** than the constant reference. **mvStrategyEncoder led on the distance to the rule threshold** with **65.85% lower MAE**. **mvCatBoost** recorded the shortest mean scoring time at **9.85 µs per candidate**, followed by **mvXGBoost** at **13.66 µs**.

## Overall prediction error

![Horizontal bars compare all 15 models. mvXGBoost has the greatest Brier reduction at 59.81%, and mvStrategyEncoder has the greatest MAE reduction at 65.85%. Longer bars are better.](../research/fifteen-model-macro.png)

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

## Predictive quality and inference cost

![All 15 models compared by Brier error reduction and mean scoring time on the same 789 candidates. Each point matches its table row by color, shape, and number. Faster models are farther left on the logarithmic scale. Greater error reductions are higher.](../research/fifteen-model-quality-vs-cost.png)

## Inference speed across all 15 models

![All 15 models ranked by mean scoring time per candidate on a logarithmic scale. Lower is faster. mvCatBoost scored a candidate in 9.85 microseconds on average, followed by mvXGBoost at 13.66 microseconds.](../research/fifteen-model-inference-speed.png)

## Pass probability by rule

![Brier error reduction for all 15 models by rule. Violet marks lower scores and yellow marks higher scores. Zero matches the reference. The 2025 profit rule has an unavailable probability score.](../research/fifteen-model-brier-by-rule.png)

**Why Net profit 2025 is marked N/A.** All 539 candidates with an observed verdict fell below the profit threshold. The study fitted no pass-probability model for this criterion, so there were no probabilities to score with Brier. All 15 models predicted the distance to the threshold for those same 539 observations, which appear in the MAE chart below.

## Distance to the threshold by rule

![MAE reduction for all 15 models by rule, on the same percent scale as the Brier heatmap. Violet marks lower scores and yellow marks higher scores.](../research/fifteen-model-mae-by-rule.png)

**Read the scale.** Yellow marks higher scores and violet marks lower scores. **+50%** means the model cut the reference error in half. **0%** matches the reference, and **negative values** indicate higher error. Gray cells marked **N/A** have no comparable score.

All 15 models had full coverage on the common set for each metric. Brier uses **5,813 pass or fail labels across 10 rules**, with the pass rate in calibration as its reference. MAE uses **6,102 exact margins across 11 rules**, with the mean training margin as its reference. The eight final-stage rules had no observed labels in this cohort. Both averages give their eligible rules equal weight.

The study used a single family-hash shard, one initialization per model (seed 7087), and native model defaults. The training cap was 8,192 eligible labels per target. The order reports observed offline prediction error on this cohort. [Model inputs and offline methodology](../research/model-comparison.md#measure-prediction-quality-offline)

## Model comparison roster

The research worker extends the comparison to additional tabular architectures. The latest research implementation also adds **mvStrategyEncoder**, which learns a representation from the executable strategy trees and then predicts rule outcomes.

![Fifteen mvGP research models grouped into six architecture families, including mvStrategyEncoder for executable strategy trees.](../research/model-family-map.svg)

[How each selector works](../research/model-comparison.md#the-selectors) · [Strategy encoding and model weights](../research/model-comparison.md#strategy-encoding-and-model-weights)

## Worker matchup process

[![Open the comparison study. Two selectors rank the same mutation menu, then the worker evaluates their chosen trading rules.](../research/model-comparison-flow.svg)](../research/model-comparison.md)
