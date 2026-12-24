# Decisions log

Every choice the reference document left open is recorded in
`docs/decisions/`, one file per decision, `D-<number>.md` with no leading
zero, so that the citation "D-123" names its file (D-352). The file is
added in the same pull request that acts on the decision, with the number
the lead assigned. The `decisions` check of `check` keeps the files in the
format below (`tools/check/decisions_check.py`).

Until the merge of PR NNN, every entry was in this file. Their bytes are
unchanged in their files; their history before the split is
`git log -- docs/decisions.md` up to that merge.

Decisions already made in the reference document are not repeated here; see its
section 2 (decision summary) and section 19 (open items).

## Format

Each file holds one entry:

```
## D-<number>: <short title>
Date: YYYY-MM-DD
Phase / issue: <phase>, #<issue>
Status: accepted | proposed | approved | decided | deferred | ruled | superseded by D-<n>, then any text

Context: what had to be decided, and why now.
Options: the alternatives considered, one line each.
Decision: what was chosen.
Reason: why, in one or two sentences.
Consequences: what this fixes or rules out later.
```

Date, Phase / issue, Status, Context, Decision and Consequences are required;
Context, Decision and Consequences may also be written in bold or as list
items. A decision that supersedes or amends another says so ("Supersedes
D-<n>", "Amends D-<n>"), and the other says "Superseded by D-<m>" or
"Amended by D-<m>".

## Open decisions carried from the reference document

| Item | Needed by |
| --- | --- |
| Licensing policy for third-party protocol stacks | Start of phase 9 |
| Linux distribution and package format | Start of phase 10 |
| Minimum hardware for the full 50,000 tags | After the phase 3 benchmark |
| Control logic model beyond function blocks and the structured-text subset | After phase 6 |

## Reserved numbers

Numbers the lead has assigned to work not yet merged. Only the lead edits
this table; a number leaves it when its file is added.

| Number | Reserved for |
| --- | --- |
| D-335 | #107 107-c2a, PR 543 |
| D-338 | #108 108-a, PR 538 |
| D-339 | #108 108-b |
| D-340 | #108 108-c and 108-e |
| D-346 | #525 part A |
| D-348 | #107 107-g PR 2, PR 542 |
| D-349 | #544 |
| D-350 | #524 |
| D-351 | #525 part B |

## Decisions

One file per decision in `docs/decisions/`.

