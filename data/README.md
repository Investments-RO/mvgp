# Data used in the paper

## Paired proposal selection

[Paired rounds](paired-rounds.json) contains one row per distinct completed round. Repeated journal emissions were removed before publication using the originating search process, generation, evaluation context, mutation scale, challenger version and outcome format. The public input retains the scale, promotion decision, number of pairs and arm totals. Row order has no temporal meaning.

| Collection | Coverage in UTC | Unit and endpoint |
| --- | --- | --- |
| admission | First completion 27 Nov 2026 21:54:08, last completion 28 Nov 02:09:11 | 150 rounds of 256 pairs. In addition to local passes, c_guided and c_control count fresh admissions to the final evaluator. |
| interval_i | After 28 Nov 01:04:12 through 29 Nov 09:47:34 | 1,873 rounds of 256 pairs. The arm totals count credited local passes. The 36 older-format rounds emitted during this interval belong to the admission collection. |
| interval_ii | 29 Nov 10:32:37 through 16:20:00, inclusive | 740 rounds of 256 pairs using the same local-pass definition. |

Each pair allocates one choice per selector. Both local outcomes must be known for local credit. Identical choices share their measured outcome. A pair is an opportunity and an executable strategy can recur. The yield denominator is all enrolled pairs in completed rounds. Broad, medium and fine are mutation scales. A challenger can be promoted, an incumbent retained, or a challenger rejected in the absence of an incumbent.

[Peer hints](peer-hints.json) counts the four joint eligibility outcomes from measured mvHH hint/local comparisons at the 28 November cutoff. It uses its own denominator.

## Paper Trading Live

[First admissions](ptl-first-admissions.json) records mutually exclusive origins, generating operators and formal-pair status. The central ledger retains the first result for each symbol, timeframe and executable-plus-risk key. The cohort covers NAS100-PERP H1 with a known origin through 29 November 16:20:00 UTC. Unknown origins are excluded. A missing operator is represented by null. Counts reported by operator and by origin are different groupings of the same strategies.

[Earlier operational observation](fleet-observation.json) retains separate timestamps for published entries, strategies in the PTL register and archived terminal verdicts. These are different reporting units.

## Historical generator observations

[Historical appendix](historical-appendix.json) contains the 26 November archive totals by generator, the configured-generation profit bands and the 27 November capture of the archived validation margins. For each generator the highest-profit attempt assigned a profit rejection supplies the shortfall. After the profit gate, sampled drawdown excesses describe up to the 100 highest-profit attempts for each generator and blocking reason. The appendix specifies the archive watermark and capture times.

The 25 November [counter snapshots](snapshots.csv), [final verdict counts](final_verdicts.csv), [local rejection counts](local_rejections.csv) and [status rates](status_rates.csv) are transcribed aggregate observations from the author's earlier working paper. These are inputs to the historical exhibits.

The [threshold distributions](threshold-distributions.json) summarize 723 retained observations from ten reason-specific pages at archive revision v1.592005.35743. Within each reason and generator, the archive request selected up to 100 attempts in descending order of holdout profit. The file gives recorded threshold values, cumulative proximity counts, quantiles, profit ties and coverage of the corresponding archive group. Comparisons among these selected attempts keep their ranking rule and measurement units explicit.
