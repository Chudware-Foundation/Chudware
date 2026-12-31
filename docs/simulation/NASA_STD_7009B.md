# Structural simulations against NASA-STD-7009B and ASME V&V 10

**In short.** Chudware does not meet NASA-STD-7009B by itself, and no program can: the standard judges a model *for one
decision*, and gives the acceptance criteria to the project and their approval to NASA's technical authority. It also
asks that **both** the tool and each model built with it are assessed. What a tool can bring is evidence. This page
lists what Chudware brings for its structural solvers (static, contact, modal, vibration, buckling, yielding, fatigue),
what it does not bring yet, and what only the project can.

This is our own reading of the standard's text
([NASA-STD-7009B](https://standards.nasa.gov/standard/NASA/NASA-STD-7009), approved 2024-03-05, change 1), and our own
assessment. Nobody outside the project has reviewed either. "R 15" below is requirement [M&S 15] of the standard.

## Levels we give ourselves

The standard scores each factor from 0 to 4. All conditions of a level have to be met, and the scores are never added up
or averaged. It sets no level to reach: the project does.

**The tool (capability).**

| Factor | Level | Why | What the next level needs |
|---|---|---|---|
| Data pedigree | 1 | Handbook material values with a source for some, no uncertainty | Values traceable to formal documents, with their scatter |
| Verification | 1, most of 2 | [Proofs, exact solutions, manufactured solutions and published benchmarks](SOLVER_VERIFICATION.md), run on every change; an estimate of the mesh error with static, modal and fatigue results | Every feature and coupling covered by a documented practice, and errors judged against a project's own limits |
| Validation | 1 | The equations suit the uses listed below. [Seven sets of published measurements](../../benchmarks/measured/README.md) agree with the solver within stated differences, but they are simple test pieces, and nobody has set limits for the difference | Measurements on a system like yours, in the range you use |
| Development technical review | 0 | No recorded review by a person who knows the field | A peer review, then an independent one |
| Development process | 1 | Version control, automatic tests, review rules, release notes | A documented and approved process with named roles |

**One study (results).** The project scores these. With what the program records today they start here:

| Factor | Without further work | What raises it |
|---|---|---|
| Use assessment | 1 if the study stays inside [the uses below](#permitted-uses-and-limits) | Earlier, similar studies that were checked |
| Input pedigree | 0–1: loads and materials are typed in | A source and a scatter for every important input |
| Uncertainty | 1: the mesh error is estimated, and the report says what else is unknown | The scatter of the inputs, entered under "How far inputs may be off" in the study or given to `run_fea_sensitivity` |
| Robustness | 0 until inputs are varied | The same study: each important input at its low and high end, and all of them off together |
| Technical review | 0 | A review of this study |
| Process | 0–1: saved study and report | A documented procedure |

## Requirement by requirement

*Chudware*: the program or this repository can do it. *Project*: only the people who own the decision can.

| Requirement | Who | Today | Gap |
|---|---|---|---|
| R 40 intended use, R 6 criticality, R 41 life-cycle plan, R 42–44 metrics, criteria and reporting needs | Project | Fields in the review record of the simulation report | – |
| R 9 technical reviews | Project | – | None held for the solvers |
| R 51 defects, from discovery to closure | Chudware | [Corrections that changed results](CHANGED_RESULTS.md), with the versions they affect; the app marks a result of an older solver | Open defects are in the issue tracker only |
| R 10 the real system, R 45 data sets kept | Both | The measured sets keep source, specimen and values | Seven sets only |
| R 46 units and coordinate frames | Chudware | mm, N, MPa, g and world axes, in the [contracts](../../contracts/README.md) and beside each value | – |
| R 11 assumptions, R 12 equations | Chudware | [Assumptions and proofs](SOLVER_VERIFICATION.md#1-the-assumptions-in-plain-language) | Consequence of each broken assumption is given for some |
| R 13 limits, R 14 permitted uses | Chudware | [Limits](SOLVER_VERIFICATION.md#5-what-is-not-proven), and [the list below](#permitted-uses-and-limits) | – |
| R 47 user guidance | Chudware | [Simulation guide](../manual/guide-simulation.md) | No page on retiring old versions |
| R 15 verified, R 16 domain of verification | Chudware | [What the tests measured](SOLVER_VERIFICATION.md#4-what-the-tests-measured) | – |
| R 17 validated, R 18 domain of validation | Both | [Measured comparisons](../../benchmarks/measured/README.md): frequencies of aluminium plates held at one end, and of two steel beams bolted together and hung free; stress at notches in aluminium sheet up to 1.5–2 % strain, and at a hole in a bent plate; the force in one bolt while a load opens its joint; how strongly a plate in a frame answers random shaking; frequencies of free panels with honeycomb and foam cores; the pull at which fibre strips broke, the compression at which thin facings on a honeycomb wrinkled, and that at which the walls of short aluminium columns buckled | Nothing measured for several bolts together, slipping, welds, stress while shaking, thin round walls that buckle, fatigue or your part |
| R 19, R 21 uncertainty of measurements and of the model | Both | Repeatability and reading error are given with the measured sets | Not combined into one figure for the model |
| R 48, R 50 capability assessment, gaps to the thresholds | Both | The table above | Thresholds are the project's |
| R 22, R 23 proposed use against permitted use | Project | The list below, and a field for the use | – |
| R 24 inputs with pedigree | Project | The report prints every input, and the review record its source and scatter | – |
| R 25 set-up and its reasons | Both | The report prints the set-up, and the review record the reasons | – |
| R 26 stay inside the limits, or mark the result | Chudware | Yielded, slid, opened, too coarse, too few modes and similar cases warn or fail, on the result and in the report | A result outside *measured* territory is not marked |
| R 27 warnings with explanations | Chudware | In the result, the report and the tools' answers | – |
| R 28, R 29 uncertainty of inputs and results | Both | Mesh error of the peak stress and of each frequency. `run_fea_sensitivity` carries the scatter of materials, loads, masses, damping, friction, preload, dimensions and the stiffness of the supports through, also to a fatigue life | The stiffness of joints; how far the lives of equal parts differ |
| R 30 sensitivity | Both | Each input alone at its low and high end, then all off together the way that is worst for the lowest margin, in the app, the report and `run_fea_sensitivity` | Dimensions only with the tool |
| R 31, R 35, R 49, R 39 result assessment and risk | Project | – | – |
| R 32 warnings to the decision maker | Both | At the top of the report. Unmet criteria, waivers and defects have a field | – |
| R 33, R 34 uncertainty of the result and how it was found, or a clear statement that there is none | Both | The report gives the mesh error and, with a scatter entered, the range of every result. Else it says that no other uncertainty is in its numbers | – |
| R 36 review findings, R 37 qualifications | Project | Fields in the review record | – |
| R 38 records | Both | Saved studies, and the report with the build of the solver | – |

## Permitted uses and limits

Inside these lines the solvers are tested; the numbers are in
[section 4](SOLVER_VERIFICATION.md#4-what-the-tests-measured) and
[section 5](SOLVER_VERIFICATION.md#5-what-is-not-proven). A release decision also needs the project's own assessment.

- One elastic, isotropic metal per part, small strain. Static, frequency and vibration studies also take materials that are stiffer in some directions. Movements and turns are small, except where a study says that it
  follows large ones.
- Yielding with one straight hardening line, loaded once in one direction.
- Frequencies of parts and of glued, bolted or welded assemblies that stay closed. Damping is an input. It cannot be
  computed.
- Frequencies of flat panels with a honeycomb core: within 3.3 % of two measured ones. With a soft foam core they read 8 to 24 % high, so measure
  the shear modulus of such a core.
- Vibration, shock and random response as a sum of the modes solved, on a joint that does not slip or open.
- Loads, supports and contact as entered. A clamp is perfectly rigid, and real ones are not: measured plates swung
  2 to 17 % slower in their first bending than a rigid clamp says. A bolted joint is stiffer than `bolts` says and softer
  than bonded faces: 4 to 5 % and 1 to 3 % in the measured frequencies that depend on it.
- The force in a bolt while its joint is closed: within 1.6 % in one measured joint. As the joint opens it read up to 7 % low, so
  leave a margin there or keep the joint closed.

Not covered: composites and cores outside static, frequency and vibration studies, their strength under repeated stresses, curved facings that wrinkle, dimples over the cells of a honeycomb, creep, cracks that grow, rate effects, rubber,
fluid–structure coupling, and vibration of joints that rattle.

## ASME V&V 10

[V&V 10-2019](https://www.asme.org/codes-standards/find-codes-standards/standard-for-verification-and-validation-in-computational-solid-mechanics)
(reaffirmed 2025) is guidance for solid mechanics models, without levels or a certificate; NASA-STD-7009B names it as a
recommended practice. **We have not read it.** It is sold, and its text may not be put here. The map below follows an
open report on the same framework by people from the same community,
[LA-14167-MS](https://www.osti.gov/biblio/835920) (Los Alamos, 2004), and has to be checked against the standard itself.

| Step | Chudware | Missing |
|---|---|---|
| Name the reality of interest, the quantities to predict and the accuracy they need | – | Project, for each decision |
| Conceptual and mathematical model, with assumptions | [Sections 1 to 3](SOLVER_VERIFICATION.md) | – |
| Code verification: is the program right? | Exact and manufactured solutions with their order of convergence, benchmarks, automatic tests | – |
| Calculation verification: is this mesh fine enough? | Mesh error with the result; [how to refine](SOLVER_VERIFICATION.md#p18-how-to-put-an-error-bar-on-your-own-result) | Not for every quantity |
| Hierarchy: single parts first, then joints, then the assembly | Three sets of single parts, one that goes from single beams to the bolted pair, and one joint with a single bolt | Joints that slip, welds, larger assemblies |
| Validation experiment, planned with the prediction made first | [How to add one](../../benchmarks/measured/README.md#adding-a-test-of-your-own) | Ours use published tests, so nothing was predicted beforehand |
| Uncertainty of experiment and calculation, compared as distributions | Differences, value by value | Quantified uncertainty |
| Decide whether the agreement is good enough, else revise | – | Project |

## What comes next

In this order:

1. More measured joints: several bolts, welds, then vibration response.
2. The same ranges for fatigue life, and for how far joints give way.
3. An independent review of the solver evidence. This needs people from outside.
