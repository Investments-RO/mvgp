# Model-Guided Variation in Genetic Programming

*Selecting Trading-Rule Mutations with Gradient-Boosted Trees*

[Marian Vasile](https://marianvasile.com) &middot; Working paper, version 1.2c &middot; 29 November 2026

[Download the paper (PDF)](https://github.com/Investments-RO/mvgp/releases/latest/download/Model-Guided-Variation-in-Genetic-Programming.pdf)

[Cite the version 1.2c preprint on Zenodo (DOI 10.5281/zenodo.24658477)](https://doi.org/10.5281/zenodo.24658477)

At each eligible opportunity a genetic program offered the same mutations to a tree-guided selector and an unscored control. Each selector chose one mutation. The study measured how often the chosen rule passed the local development checks.

| Observation interval | Choices per selector | Guided passes | Control passes | Additional passes per 100 choices |
| --- | ---: | ---: | ---: | ---: |
| I | 479,488 | 131,446 | 100,219 | +6.51 |
| II | 189,440 | 60,571 | 49,901 | +5.63 |

Broad, medium and fine search each favored guidance in both intervals. The paper specifies the boosting objective, criterion-level probability and margin models, calibration rules, paired challenger promotion, and the decomposition of the change in yield by mutation scale. The experiments ran in a private multi-machine rack.

A separate ledger counted 49,609 unique first admissions to Paper Trading Live with known proposal origin. It attributed 11,273 to guided proposals only, 3,321 to control only, 0 to both and 35,015 to other origins. Production assigned unequal numbers of opportunities to guided and control choices. The ledger describes which strategies reached paper trading under that allocation.

Peer hints (mvHH) carry a representative executable rule and development evidence between populations. A compatible recipient can evaluate a new mutation of the donor or reuse a complete matching observation for the same rule. The paper follows both paths and explains how a peer-guided outcome is measured alongside a local alternative.

The historical simulator charges a configurable commission, set to 0.015% of executed notional at entry and again at exit. The paper reports net historical profit for admitted strategies and explains how this differs from AlphaQCM's signal-correlation metric. A forthcoming paper will study an AI orchestrator that starts and stops strategies drawn from this pool.

## Reproduce the PDF

Install PowerShell, Tectonic, and Python 3.11 or later with ReportLab. From the repository root, run this command in PowerShell.

~~~powershell
./build.ps1
~~~

The build reads the included data, recalculates the tables and figures, then writes **build/manuscript.pdf**. Tectonic downloads its TeX resources on the first build. To select an installed Python interpreter, pass its path with the `-Python` parameter.

## Sources and data

- [Manuscript](manuscript.tex) and [editable sections](sections/) covering mutation selection, peer transfer and the measured results.
- [Data dictionary](data/README.md) with the unit, cutoff and interpretation of each public input.
- [Exhibit generator](reproduce.py), [experimental protocol](protocol.md) and [bibliography](references.tex).

To extend the study, retain the endpoint definition and both arm totals for each recorded round. Define the inclusion rule for each new cohort and add it to the exhibit generator before rebuilding.
