# Evidence and units of observation

## Selection of mutations

[Paired rounds](paired-rounds.json) contains one row per distinct completed comparison round. Each arm received one choice per opportunity from the same set of alternatives. Duplicate announcements were removed before aggregation. Row ordering carries no chronological meaning.

| Collection | Completed rounds | Pairs per round | Recorded endpoints |
| --- | ---: | ---: | --- |
| admission | 150 | 256 | Local development passes and fresh admissions to the final evaluator |
| interval_i | 1,873 | 256 | Credited local development passes |
| interval_ii | 740 | 256 | Credited local development passes |

The local-pass comparison uses two nonoverlapping intervals with the same endpoint definition. The admission collection uses its own additional endpoint. A credited local pass requires both arm outcomes to be known. Identical choices share one measured outcome. Broad, medium and fine denote mutation scales. Promotion, retention and rejection are decisions on complete rounds. They are not inclusion criteria.

## Peer transfer

[Peer hints](peer-hints.json) records both development-eligibility outcomes from each completed transfer comparison. The four mutually exclusive cells count both eligible, peer-guided only, local only and neither. Their sum is the number of completed comparisons. The table does not distinguish donor variation from exact observation reuse.

## Paper trading

[First admissions](ptl-first-admissions.json) groups unique first admissions by proposal origin, generating operator and formal-pair status. The strategy identity includes the executable and its risk configuration within the symbol and timeframe. Each admitted strategy is counted once. The cohort corresponds to interval II and comprises records with known origin. An unrecorded operator is null. The operator groups and origin totals describe the same admitted strategies. They can be used to reconstruct the first-admission tables independently of the paired-round calculations.

## Historical profit after execution costs

[Historical accounts](historical-net-equity.json) gives the first 100 consecutive distinct admissions in that cohort. Admission order fixed inclusion before terminal balances were retrieved. To preserve anonymity the file lists balances in ascending order. Each value represents one independent USD account on the same market history, with the opening deposit and per-fill commission recorded alongside. Equal balances from distinct strategies remain in the sample. The generator subtracts the deposit from each final liquidated balance and computes the minimum, median and maximum in cents before rounding to the nearest cent for display.

[Acceptance-period maximum](holdout.json) records a separate statistic from the 2026 period on a freshly funded account. The observation is the maximum net dollar profit among occupied parent slots with passed final evaluation, together with the required threshold. The slots can belong to related strategies. Neither exhibit measures trading after PTL admission.
