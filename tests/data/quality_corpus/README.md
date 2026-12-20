# Analysis quality regression corpus

Raw signal fixtures are executed by `skydiag_quality_corpus_runner`, which calls
the production `BuildCandidateConsensus()` implementation and writes temporary
`*_SkyrimDiagSummary.json` files. `skydiag_quality_corpus_gate_tests` then scores
only those generated summaries with `scripts/analyze_bucket_quality.py`.

## What these scenarios check

These **hand-authored signal scenarios** exercise the rules for ranking
candidates. They check that the analyzer distinguishes two views of the same
stack from independent evidence, keeps confidence low when evidence is weak,
retains useful candidates in the top three and can abstain when only historical
signals support a candidate.

Unlike precomputed Summary fixtures, candidate order, status, confidence, score,
and abstention are produced during the test by the same `CandidateConsensus.cpp`
used by the analyzer. Each scenario checks its exact candidate contract before
the generated summaries are aggregated. A broken consensus implementation must
therefore fail before the metric report can pass.

Passing this **regression test** means the analyzer still makes the expected
decisions on these six scenarios. Measuring how often it identifies a real
cause requires independently reviewed incidents.

Three scenarios deliberately pair a CrashLogger frame with Tullius's stack from
the same incident. They must remain `related / Medium`: parsing the same execution
location twice corroborates a fault location, but is not independent causal
validation. The single synthetic High positive control instead combines a strong
CrashLogger object reference with a formal actionable stack whose two weights
sum to at least 10. Keeping that positive control prevents an implementation
from satisfying this gate merely by suppressing every High-confidence outcome.

## Measuring candidate ranking on real incidents

Step 8 of the [release gate](../../../scripts/verify_release_gate.sh) scores
candidate rankings in existing `*_SkyrimDiagSummary.json` files. With no
`SKYDIAG_QUALITY_CORPUS` configured it reports `SKIPPED (not measured)`.
The overall gate can still finish successfully. Step 7 checks that the
packaged launcher can analyze a dump in headless mode.

Use a private directory of reviewed incidents. Regenerate the summaries with
the analyzer being evaluated. In each reviewed copy, preserve the analyzer's
identity fields and add the confirmed diagnosis and its origin to the existing
`triage` object. An example for an independently confirmed game crash follows.

```json
{
  "origin": "incident",
  "ground_truth_mod": "Example.dll"
}
```

The gate uses `--require-current-incidents` to check every `analyzer_build`
and reject unreadable summaries, synthetic fixtures, controlled tests and
unknown origins. It counts a dump once by `dump_identity.sha256` and links a
recapture to its original by `incident.root_incident_id`. A path or an older
`incident.incident_id` alone is insufficient for this gate. Resolve conflicting
causes before scoring. A copy with a new name adds no independent evidence.

The scorer uses the ordered `candidate_rows` when available and excludes
`stack_context` rows.
For older summaries it reconstructs the candidate list. The
[accuracy benchmark](../../../docs/DEVELOPMENT.md#accuracy-benchmark-confirmed-incidents)
scores the quick answer separately.

Specify all six thresholds for the reviewed corpus. The values below illustrate the command.

```bash
export SKYDIAG_QUALITY_CORPUS=/path/to/reviewed-incidents
export SKYDIAG_QUALITY_MIN_GROUND_TRUTH=50
export SKYDIAG_QUALITY_MIN_HIGH_CONFIDENCE_PREDICTIONS=10
export SKYDIAG_QUALITY_MIN_TOP1_ACCURACY=0.55
export SKYDIAG_QUALITY_MIN_TOP3_RECALL=0.75
export SKYDIAG_QUALITY_MIN_HIGH_CONFIDENCE_PRECISION=0.90
export SKYDIAG_QUALITY_MAX_ABSTENTION_RATE=0.35
bash scripts/verify_release_gate.sh
```

`SKYDIAG_QUALITY_CORPUS` accepts reviewed analyzer Summary files and is separate
from these raw signal scenarios. A real corpus should cover at least the same
important evidence shapes, but these synthetic fixtures must never be mixed into
its accuracy denominator.

Real dumps carry usernames and drive letters, so keep that corpus out of the
repository.

An incident joins the corpus once its cause is confirmed independently of this
tool — a source-level fix, a reproduction that disappears when one mod is
removed, or an author confirming the bug. A cause that came from reading this
tool's own report must not become its own ground truth.

## Fixture and execution contract

Source files are named `*_signals.json` and contain:

| Field | Role |
|---|---|
| `_fixture_kind` | Versioned raw-signal schema identifier |
| `scenario_id` | Stable synthetic incident and output filename key |
| `ground_truth_mod` | Expected answer for this designed scenario, not real-incident ground truth |
| `signals[]` | Inputs mapped directly to production `CandidateSignal` fields |
| `expected_candidates[]` | Exact ordered subset of generated candidate fields to pin |

The runner intentionally accepts ASCII fixture identifiers only. Production
Unicode canonicalization remains covered by `skydiag_candidate_consensus_tests`;
keeping this corpus ASCII makes the generated cross-platform Summary JSON
deterministic.

The source directory must not contain `*_SkyrimDiagSummary.json`. Summaries are
always created in a temporary directory during the test, which prevents a stale
checked-in prediction from bypassing the production consensus code.
