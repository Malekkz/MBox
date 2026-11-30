# Broken corpus cases

Cases that are wrong on purpose, one per way a case of `../corpus/` can get
a relation or a pin wrong (`same-hash-as`, `other-hash-than`,
`same-names-as`, `names`, `expanded-files`; see `../corpus/README.md`).
`Corpus.ABrokenRelationOrPinFailsTheRun` checks each with the corpus
runner and expects it to fail, so the runner's checks are themselves
tested. `base` is the valid case the others relate to. The corpus run does
not read this directory.
