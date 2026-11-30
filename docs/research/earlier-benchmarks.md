# Earlier offline benchmarks

[All 16 models on a common cohort](../xgboost-vs-all/README.md#overall-prediction-error) · [Study methodology](model-comparison.md#measure-prediction-quality-offline)

## Eight-model follow-up

The follow-up evaluated **8 models on 6,754 candidates from 5,735 held-out strategy families**. It adds the experimental quantile models **mvIQN** and **mvQRDQN**. Families, parents, and executable candidates already seen in the earlier corpus were excluded. Each rule score averages five initializations. The overall scores give equal weight to the 11 measured local criteria.

### Prediction error across eight models

![Brier and MAE error reduction for all eight models. mvXGBoost leads on both reported metrics with 68.03% Brier error reduction and 61.32% MAE reduction.](eight-model-macro.png)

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

![Color heatmap of Brier error reduction for all eight models on all eleven local criteria.](eight-model-brier-by-rule.png)

### Margin predictions by rule

![Color heatmap of MAE reduction for all eight models on all eleven local criteria. It uses the same percent scale as the Brier heatmap.](eight-model-mae-by-rule.png)

The models covered **53,497 known pass or fail outcomes** and **51,204 exact margins** across the local rules. The eight final-stage rules had zero observed labels in this cohort, so the averages apply to local criteria. [Offline study methodology](model-comparison.md#measure-prediction-quality-offline)

## Offline model benchmark

The earlier offline pilot compared **mvXGBoost, mvCatBoost, mvTabM, mvMLP, mvLSTM, and mvGNN**. Of **61,260 candidates**, it reserved **7,642 from 6,126 strategy families** for evaluation. Fitting, calibration, and tuning used separate families. The charts cover the **11 local rules** with known outcomes in the held-out split.

### Prediction quality across six models

![Offline benchmark. mvXGBoost led the six models with a 67.76% reduction in Brier error and a 62.86% reduction in mean absolute error relative to constant references.](pilot-predictive-quality.png)

**Brier error** measures the quality of a condition's predicted pass probability. Its reference is the pass frequency in the calibration split. **Mean absolute error (MAE)** measures how far the predicted margin is from the observed margin to the threshold. Its reference is the mean margin in the training split. The benchmark gives each measured rule equal weight.

### Predictive quality and CPU cost in the six-model pilot

![Scatter plot of the six models. The horizontal log scale shows median CPU inference time per candidate. The vertical scale shows Brier error reduction.](pilot-quality-vs-cost.png)

Each point uses the median time to score one candidate across all available criteria in the pilot's CPU run. **mvXGBoost** had the lowest median inference time at **15.94 µs per candidate** and the largest reduction in Brier error. Training time and end-to-end simulation are separate measurements.

### Validation on a later cohort

![Paired validation intervals on a later cohort. Choosing the model by rule improved Brier error reduction by 2.79 percentage points and MAE reduction by 3.17 percentage points relative to historical mvXGBoost.](pilot-temporal-validation.png)

The frozen per-rule selector improved on historical mvXGBoost across **58,441 candidates from 48,093 families** after excluding overlap with the earlier cohort. The intervals are paired at the strategy-family level. These outcomes measure predictions of historical rule checks. [Offline study methodology](model-comparison.md#measure-prediction-quality-offline)
