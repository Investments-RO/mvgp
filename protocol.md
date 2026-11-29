# Prospective comparisons for model-guided variation

The paper measures the yield of the choice between mutations during adaptive search. This design extends that comparison to independent search runs and peer-guided variation. Each experiment has its own outcome, unit of replication and denominator.

## Model-guided and unscored variation

For a choice-level comparison, give the learned selector and the unscored control the same eligible mutations of a parent and one choice each. Preserve the distribution of the unscored policy over eligible alternatives. Count a shared choice once for evaluation and credit its observed outcome to both arms. Retain both candidate identities, the common choice set, the search scale, the local and final outcomes when observed, cache use and the number of pairs with complete adjudication. These records identify the fraction of opportunities where the choices differ, the proportion of disagreements that favor guidance and the net change in passes per registered opportunity.

For a run-level comparison, start matched runs with the same seed block, initial population, grammar, variation operators, market data, cost assumptions and stopping budget. Enable learned selection in one arm and use the unscored policy in the other. Keep proposal opportunities, fresh evaluations and elapsed time as separate resource measures. A primary outcome could be the fraction of runs producing a first admitted strategy under the declared budget. Define the strategy key and initial registry before assigning arms. Each run needs its own copy of that starting registry to measure independent discovery. The paired seed block is the unit of replication. Retain incomplete runs and state which endpoint values remain unknown.

A comparison of training budgets can hold the candidate menu and subsequent evaluation cohort fixed while changing only the number of eligible training examples. For a binary predictor, compare held-out calibration and Brier score on common labeled outcomes. For numerical margins, compare absolute and squared errors on the same exact observations. Record fit time, scoring cost, the fraction of menus on which the models disagree, and the measured direction of the outcome difference on those menus. The choice-level experiment evaluates a given menu distribution. The run-level experiment also allows the population to change after different edits are selected.

## Peer-guided variation

For each eligible transfer opportunity, preserve the receiving process's local candidate and the offspring produced using the peer hint. Apply the same development checks to both. Record the four joint outcomes, including pairs where neither is eligible. Also record scheduled opportunities, offers, accepted hints and completed pairs as different stages. Steps before the completed pair describe coverage of the transfer policy. Joint outcomes describe the resulting choices conditional on reaching the comparison.

To study the contribution of peer exchange over complete runs, match initial conditions and resource budgets while enabling or disabling access to otherwise eligible peer information. Keep training and evaluation data boundaries fixed. Record which families received transfer opportunities and how often. A receiving policy with selective uptake estimates the effect of offering exchange under that policy. This differs from assigning a peer mutation at every possible slot.

## Validation and prospective market outcomes

For each gate, retain the eligible and executed counts, observed passes and failures, missing outcomes, and the first recorded blocking reason. Compute profit margins against the threshold applicable to that attempt, in the same monetary units. Compute upper-bound margins as threshold minus observed value. A later gate that was skipped after an earlier stop has an unobserved outcome. Estimating a complete joint failure table would require additional evaluations on an explicitly selected sample, with the inclusion probabilities retained.

An evaluation on subsequent market data requires a frozen candidate-selection rule, candidate roster, risk assumptions, scoring rule and an untouched market period declared before any observations from it influence selection. Report the fraction of search runs nominating a candidate and the outcomes among selected candidates separately. Repeated discovery of the same executable and risk configuration requires one market evaluation linked back to all relevant selections. Report outcomes in trading units, including closed trades, costs, net return and drawdown. Different candidate runs evaluated on one market path share that realization.

## Reporting

Declare the primary endpoint, unit, allocation, timing boundary and treatment of incomplete outcomes before collection. Publish aggregate counts and the transformations used to construct each exhibit. Keep the denominators for proposal opportunities, terminal attempts and unique first admissions distinct throughout the analysis.
