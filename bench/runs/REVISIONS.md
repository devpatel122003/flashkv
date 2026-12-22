# Run revisions

Each run's `meta.json` records the commit it was measured on. The project's
history was rewritten once (commit authorship normalized), which changed
commit hashes. This table maps each revision recorded in a run to the
commit with the same content on `main` today. A run marked dirty in its
`meta.json` had uncommitted changes on top of that commit.

| Recorded revision | Commit on main | Runs | First run |
|---|---|---|---|
| `633437ade7cc` | `ce83d22fc7a7` | 6 | 20261222-015504-e1-v1-O0-python |
| `7978e6a7bf44` | `7b194df28752` | 7 | 20261222-015902-e8-sync-vs-group-delay0 |
| `05455d44d44d` | `8954f632a236` | 9 | 20261222-020704-x2-eventloop-fixed-pipe1 |
| `02520bd71324` | `a6daec0bf31e` | 1 | 20261222-023352-inproc |
| `9f8ccc0c03fa` | `62ccca45549f` | 3 | 20261222-033944-x4-flashkv-pipe16-batch |
| `0aefe2942869` | `ea2a67c0d5be` | 3 | 20261222-034716-x5-flashkv-pipe16 |
| `16294ee1166b` | `0ce1f4ec5e88` | 2 | 20261222-035032-x6-memory-before |
| `ba22089af264` | `6838729c35b4` | 5 | 20261222-035214-x7-loops-threads |
| `9f4b3829da36` | `7ec89a2bd94c` | 10 | 20261222-040941-x8-groupwait-d0-w0 |
