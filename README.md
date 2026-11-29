# Model-Guided Variation in Genetic Programming

*Selecting Trading-Rule Mutations with Gradient-Boosted Trees*

[Marian Vasile](https://marianvasile.com) &middot; Working paper &middot; 29 November 2026

[Download the paper (PDF)](https://github.com/Investments-RO/mvgp/releases/latest/download/Model-Guided-Variation-in-Genetic-Programming.pdf)

At each eligible opportunity a genetic program offered the same mutations to a tree-guided selector and an unscored control. Each selector chose one mutation. The study measured how often the chosen rule passed the local development checks.

| Observation interval (UTC) | Choices per selector | Guided passes | Control passes | Additional passes per 100 choices |
| --- | ---: | ---: | ---: | ---: |
| 28 Nov 01:04:12 to 29 Nov 09:47:34 | 479,488 | 131,446 | 100,219 | +6.51 |
| 29 Nov 10:32:37 to 16:20:00 | 189,440 | 60,571 | 49,901 | +5.63 |

Broad, medium and fine search each favored guidance in both intervals. The paper specifies the boosting objective, criterion-level probability and margin models, calibration rules, paired challenger promotion, and the decomposition of the change in yield by mutation scale. The experiments ran in a private multi-machine rack.

A separate ledger counted 49,609 unique first admissions to Paper Trading Live with known proposal origin. It attributed 11,273 to guided proposals only, 3,321 to control only, 0 to both and 35,015 to other origins. Production assigned unequal numbers of opportunities to guided and control choices. The ledger describes which strategies reached paper trading under that allocation.

The extended edition examines the distribution of round gains, the bounds on pairwise disagreements identified by the published arm totals, and how production exposures affect the interpretation of PTL origin counts. A separate analysis of the recurrent-surrogate search shows how the CPU configuration obtained 137 local passes in the same 1,496 seconds that the GPU configuration obtained 8. The two configurations used different search policies.

## Reproduce the PDF

Install PowerShell, Tectonic, and Python 3.11 or later with ReportLab. From the repository root, run this command in PowerShell.

~~~powershell
./build.ps1
~~~

The build reads the included data, recalculates the tables and figures, then writes **build/manuscript.pdf**. Tectonic downloads its TeX resources on the first build. To select an installed Python interpreter, pass its path with the `-Python` parameter.

## Sources and data

- [Manuscript](manuscript.tex) and [editable sections](sections/) covering methods, results and historical mGen1 through mGen4 validation margins.
- [Data dictionary](data/README.md) with the unit, cutoff and interpretation of each public input.
- [Exhibit generator](reproduce.py), [experimental protocol](protocol.md) and [bibliography](references.tex).

To extend the study, retain the endpoint definition and both arm totals for each recorded round. Give each new interval its own UTC boundaries in the data and add it to the exhibit generator before rebuilding.
