# Reviewing a simulation for orbital hardware

**Current disposition — engineering exploration only.** No Chudware solver has
project approval for flight qualification through this repository. A passing
regression run cannot release a part. The [credibility program](ACCREDITATION_PROGRAM.md)
defines internal evidence levels and their review process.

## Start with one decision

Name the hardware revision, interfaces, load case, quantity of interest, acceptable
error, uncertainty allowance and decision owner **before** running comparisons.
For example, a review might ask whether relative motion at an optical mount stays
within an alignment allocation under a specified interface acceleration and
temperature field. Stress, preload retention and fatigue each need their own
requirements and evidence. Record unsupported physics as open work.

Obtain the controlling contract, launch provider interface document, environment
specification, mission phases and verification matrix from the responsible project.
Identify the approving authority and independent reviewers. Agree in writing which
claims analysis can support, where test evidence is required, and which changes
require another review. Never infer loads, safety factors, cycle counts, test
levels or an acceptable model error from example files.

## Which approval applies?

| Decision | Who to involve and what to request |
| --- | --- |
| Use this model and tool for an identified qualification decision | Ask the project's technical authority for the applicable verification, validation and accreditation process. For covered NASA projects, [NPR 7150.2D §4.5.6](https://nodis3.gsfc.nasa.gov/npg_img/N_PR_7150_002D_/N_PR_7150_002D_.pdf#page=36) and [SWE-070 guidance](https://swehb.nasa.gov/spaces/SWEHBVD/pages/102695452/SWE-070%2B-%2BModels%2BSimulations%2BTools) address qualification tools. [NASA-STD-7009B](https://standards.nasa.gov/standard/NASA/NASA-STD-7009) puts acceptance criteria with the program or project and their approval with the delegated NASA technical authority. Use the [implementation handbook](https://standards.nasa.gov/standard/NASA/NASA-HDBK-7009) to plan the evidence. |
| Independently assess the simulation practice | Scope a technical review of the solver, reference solutions and application with an independent specialist. [NAFEMS code verification](https://www.nafems.org/publications/code-verification/) identifies benchmark resources. Its [maturity assessment](https://www.nafems.org/services/simulation-maturity-assessment/) evaluates an organization's capability. [PSE certification](https://www.nafems.org/professional-development/certification/about/) concerns an individual practitioner. |
| Obtain traceable measurements | Request a laboratory's current [ISO/IEC 17025](https://www.iso.org/ISO-IEC-17025-testing-and-calibration-laboratories.html) scope and certificate. Verify that the site, method and range cover the measurements. Request calibration records, uncertainty, raw data and test deviations. That scope applies to the laboratory activity. |
| Certify an organizational quality system | Ask the customer which scheme is required. Review the [IAQG aerospace certification scheme](https://iaqg.org/certification/) and [NAFEMS simulation quality guidance](https://www.nafems.org/publications/resource_center/ESQMS-01/). A process audit leaves the physical predictions and hardware decision to their own reviews. |

These are routes to investigate. Record the exact editions, changes, contractual
applicability and approved tailoring for the mission. Do not silently adopt a newer
standard or extend one customer's acceptance to another vehicle.

## Build a reviewable case

1. **Freeze the configuration.** Keep source commit and dirty diff, binary hashes,
   build options, mesher, external solver versions, OS, thread count, seeds, units,
   input files and hashes, material sources and parameter ranges. Retain the original
   assembly configuration, body transforms, exclusions, joints, mass, centre of mass
   and inertia in a named frame. Check solid validity, length scale, gaps, overlaps
   and load paths against controlled CAD. A display tessellation or a successful
   file conversion alone provides no assurance about these properties.
2. **Verify implementation.** Run independent analytic or manufactured solutions,
   with signed local fields and integrated quantities. Exercise rejection paths for
   unsupported models, unconstrained components, missing data and nonconvergence.
   Retain skips and failures beside passes. For mechanics use the framework in
   [ASME V&V 10](https://www.asme.org/codes-standards/find-codes-standards/standard-for-verification-and-validation-in-computational-solid-mechanics/2019).
   For fluids and heat transfer see
   [ASME V&V 20](https://www.asme.org/codes-standards/find-codes-standards/standard-for-verification-and-validation-in-computational-fluid-dynamics-and-heat-transfer).
3. **Verify this solution.** Track the same physical quantities and locations
   through at least three systematically refined meshes and, where applicable,
   three time steps. Separate iterative error from spatial and time discretization.
   Report solver residuals, conservation, element quality, observed changes and
   remaining numerical uncertainty. Investigate moving peaks, singularities,
   oscillation or a change in failure mode before estimating an asymptotic error.
   A converged reaction can balance an incorrect applied load.
4. **Compare independently.** Have another analyst reconstruct the problem,
   preferably with independent meshing and solver implementations. Check units,
   reference frames, boundary conditions and output reductions before comparing.
   A second front end using the same solver shares its numerical errors. The
   [internal gates](ACCREDITATION_PROGRAM.md#5-internal-evidence-gates) require
   distinct comparisons for a family claim.
5. **Validate against hardware.** Freeze predictions before opening holdout data.
   Correlate coupon, joint, subassembly and integrated tests as appropriate. Match
   instrumentation locations, fixture flexibility, sensor response and test
   conditions. Separate calibration data from validation data. Include measurement
   uncertainty, input variability, model discrepancy and correlations. Record the
   tested range and any extrapolation separately.
6. **Review and control changes.** Compare the uncertainty-bounded prediction
   with the requirement using the approved decision rule. If the uncertainty spans
   the limit, leave the decision open. Record dispositions for every exception.
   Preserve the signed scope, exclusions, expiry, retest triggers and superseded
   records. Reassess changes to hardware, interfaces, environment, material data,
   solver, mesher, tolerances, scripts or acceptance criteria.

## Evidence to request by failure mode

Use this table to identify missing evidence. It includes analyses and tests that may
require external capabilities. It makes no claim that the application implements
every listed method.

| Domain | Checks and observations for the application |
| --- | --- |
| Static strength, joints and contact | Confirm pressure area, direction, force and moment about a shared origin. Compare stresses at physical locations, raw peaks, fixture exclusions, strains, deflections, joint slip and separation. Check material allowables by lot, process, orientation and temperature. Instrument representative load paths. |
| Stability, vibration and shock | Assess initial imperfections, preload, geometric nonlinearity and contact changes where relevant. Match mode shapes and effective modal mass by axis, damping and interface conditions. Check response spectra, frequency range, truncation and local interface loads against the applicable survey, vibration and shock data. A linear buckling multiplier alone cannot establish collapse capacity. |
| Fatigue and fracture | Preserve signed cycle history, sequence, mean stress, multiaxial effects, stress concentrations, scatter, environment and inspectability. Check yielding before using elastic life estimates. Evaluate damage tolerance, flaw growth, inspection limits and service-life requirements separately. Runout has a finite test duration. |
| Thermal and thermomechanical | Reconcile integrated energy over each duty cycle, sinks on disconnected regions, conductive interfaces, contact conductance, radiation exchange, optical-property changes, view factors, eclipse and hot/cold attitudes. Transfer gradients and reference temperatures into the stress model. Correlate to thermal-balance and thermal-vacuum data. A conduction check alone cannot establish radiative equilibrium. |
| Fluids and pressure networks | Match operating fluid, properties, compressibility, flow regime and wall treatment. Record actual Reynolds number, conservation, pressure loss, heat balance and time histories. Justify continuum applicability before using a continuum model in rarefied conditions. Validate against instrumented flow or pressure tests within the operating envelope. |
| Coupled systems | Bound reaction loads from mechanisms, harness and connector loads, electrical dissipation, fault cases and controller states. Check mass, energy and load transfer across interfaces. Address radiation, outgassing, contamination and other mission hazards through the responsible disciplines. |

For applicable NASA missions, review [structural and service-life factors](https://standards.nasa.gov/standard/nasa/nasa-std-5001),
[payload testing](https://standards.nasa.gov/standard/NASA/NASA-STD-7002) and
[fracture control for human-rated hardware](https://standards.nasa.gov/standard/NASA/NASA-STD-5019).
Use [GSFC GEVS](https://standards.nasa.gov/standard/GSFC/GSFC-STD-7000) where invoked.
For an ECSS program review the [structural finite element model standard](https://ecss.nl/standard/ecss-e-st-32-03c-structural-finite-element-models/)
and [thermal analysis handbook](https://ecss.nl/home/ecss-e-hb-31-03a-15november2016/).

## Copy one record per requirement and load case

| Review field | Record |
| --- | --- |
| Decision, hardware serial or revision, phase, requirement ID and edition | Open |
| Quantity, units, frame, location, sign convention and extraction procedure | Open |
| Agreed limit, error allowance, uncertainty rule, exceptions and approval date | Open |
| Configuration manifest, inputs, analysis assumptions and exclusions | Open |
| Analytic checks, solver logs, refinement results and unresolved failures | Open |
| Independent implementation, analyst, raw comparisons and discrepancies | Open |
| Test plan, instrument calibration, held-out observations and uncertainty | Open |
| Prediction, uncertainty interval, applicable margin and validity envelope | Open |
| Independent reviewer, technical authority, written decision and retest triggers | Open |

Keep controlled drawings, raw test files and sensitive program information in the
project's approved evidence store. Link records by immutable identifiers. The absence
of a written decision leaves qualification open.
