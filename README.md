# Hospital Emergency Room & Triage Flow Simulator

Data Structures and Algorithms course project, Project 1. A discrete-event simulation of an
emergency room: time moves in one-minute timesteps from 1, patients are triaged, wait for a bay in
their clinical zone, get treated (sometimes with diagnostic tests that hold the bay), then are
discharged or walk out. The program reads a scenario file and writes an event report plus the
aggregate statistics.

## Build and run

```bash
make                # builds ./er_sim with g++ -std=c++17
make run            # silent mode on the professor's sample input, prints the report
make interactive    # same sample, one screen per timestep, press Enter to advance
./er_sim input.txt out.txt                        # silent mode, report into a file
./er_sim input.txt out.txt -i                     # interactive mode
./er_sim input.txt out.txt --alpha 10 --cleaning 1  # optional tuning
```

## Files

| File | What it holds |
| --- | --- |
| `src/er_sim.h` | `Config`, `Patient`, `Bay`, `Clinician`, the abstract `Event` with `ArrivalEvent` / `DiagnosticEvent` / `LeaveEvent`, `UI`, `ERSimulator`, `IOManager` |
| `src/er_sim.cpp` | the models, the five-phase pipeline, the statistics, input parsing and the report writer |
| `src/main.cpp` | `UI::show` (the interactive snapshot) and the command line |
| `Makefile` | build, run, interactive, clean |
| `samples/sample_input.txt` | the professor's sample input from section 6.3 of the brief |

## The timestep pipeline (in `ERSimulator::run`)

1. `completions()` - triage assessments, diagnostics and treatments that end at this timestep,
   plus clinicians coming back from a break. A finished triage puts the patient on the zone
   waitlist; a finished treatment discharges the patient. Both the nurse and the bay are free for
   the assignment phase of the same timestep.
2. `events()` - the `A`, `D` and `L` lines stamped with this timestep, popped from a
   `std::priority_queue` ordered by (timestamp, input order).
3. `escalation()` - every waiting patient whose wait crossed another `EscalationThreshold`
   boundary moves one step up, so their score grows by `alpha`. The heaps are drained and refilled
   because a changed score changes their order.
4. `assignments()` - free triage nurses take the FIFO triage queue; then each free physician takes
   the best waiting patient that has a free bay (ESI 1 may fall back to an ACUTE bay when every
   RESUS bay is taken).
5. `walkouts()` - patients still waiting after that, and past `MaxWait`, leave as `Left_LWBS`.
   ESI 1 and ESI 2 never walk out.

## Data structures

`std::priority_queue` for the event queue and the three zone waitlists, `std::queue` for the triage
queue, `std::unordered_map<int, Patient*>` for the PID lookup that the `D` and `L` lines need, and
`std::vector` for bays, clinicians and the departed-patient records. These are the containers the
brief names in its own "Recommended Data Structures" table.

The waitlist order is `(-PriorityScore, AT, PID)`: lowest ESI first (the score already encodes it),
then highest dynamic score, then earliest arrival, then smallest PID.

`PriorityScore = (6 - ESI) * 100 + alpha * floor((now - AT) / EscalationThreshold)`

## Where each requirement lives

| Requirement (document section) | Code |
| --- | --- |
| Discrete timesteps, the five-phase order (2, 10) | `run`, `completions` ... `walkouts` |
| Patient attributes and status machine (3.1) | `Patient`, `PatientStatus` |
| Bays with Free / Occupied / Cleaning (3.2) | `Bay`, `discharge`, `completions` |
| Nurses, physicians, break policy (3.3) | `Clinician`, `releaseStaff`, `completions` |
| TT / BT / DT / WT / ST (4) | `Patient::waitTime`, `Patient::serviceTime` |
| Critical and zone waitlists (5.1) | `waitlists_`, `WaitOrder`, `pickBay` |
| ESI 1 overflow into ACUTE (5.1) | `bayFor` |
| Diagnostics hold the bay (5.2) | `startDiagnostics`, `completions` |
| Walkouts and the `L` event (5.2) | `walkouts`, `explicitLeave` |
| PriorityScore escalation (5) | `Patient::priorityScore`, `escalation` |
| Input format and validation (6.1, 6.2) | `IOManager::readInput` |
| Output records sorted by DT (6.4) | `run` (sort), `IOManager::report` |
| Aggregate statistics (6.4) | `ERSimulator::statistics`, `IOManager::report` |
| Interactive mode (7.1) | `UI::show` in `main.cpp` |
| Silent mode (7.2) | `UI` with `interactive_ == false` |
| Class design (8) | `ERSimulator`, `Patient`, `Bay`, `Clinician`, `Event` + three derived, `IOManager`, `UI` |
| No global state (10) | every field lives inside `ERSimulator` |

## Decisions the document leaves open

| Question | Chosen | Why |
| --- | --- | --- |
| `alpha` | 10, `--alpha` | Not in the input file, so it must be a constant. 10 makes one escalation step a tenth of one ESI level: 10 steps to overtake one level. |
| Cleaning duration | 1 timestep, `--cleaning` | The document says "brief turnaround buffer" with no number. With 1 the bay is free again next timestep, because the discharge already happens in the completion phase of the discharge timestep. |
| What counts as a triage timestep | nurse starts at TT, patient on the waitlist at TT + 2 | The only reading that reproduces the document's own walkthrough (P101 arrives at 1, is triaged by 3, bay at 3, WT 2). |
| Physician during diagnostics | stays with the patient | The document only says the bay stays reserved. Keeping the physician means "treatment resumes" needs no re-assignment. |
| `L` event | waiting patients, and a patient mid-triage (the nurse is freed); ignored with a warning for anyone already treated | The event is documented as applying to patients "still waiting and not yet assigned a bay". |
| Walkout check position | after assignment | The document lists walkouts last and calls them "unassigned patients", so a patient who can get a bay this timestep is treated. |
| Escalation scope | zone waitlists only | They are the ones ordered by `PriorityScore`; the triage queue is plain FIFO. |
| Utilisation | occupied bay-ticks / (bays x time); busy staff-ticks / (staff x time) | Break time counts as not busy. |

## The sample input, and one problem in the document

`samples/sample_input.txt` is the sample from section 6.3. `make run` prints:

```
14 103 4 4 2 10 Discharged
20 101 3 1 2 19 Discharged
22 102 1 2 0 20 Discharged
27 104 2 10 2 17 Discharged
```

The first example line in section 6.4, `22 102 1 2 0 20 Discharged`, comes out exactly. The second
one, `25 103 4 4 21 0 Left_LWBS`, cannot come out of this input under the document's own rules:
patient 103 is ESI 4 for FAST, the scenario has 3 free FAST bays and 2 free physicians, so it is
triaged at 4, bayed at 6 and discharged at 14, and `L 25 103` then has nothing to remove.

That line only appears if patient 103 can never get a bay. Change the third number of the header
line from `3` to `0` (no FAST bays) and the same run prints
`25 103 4 4 21 0 Left_LWBS` exactly as the document shows (WT = 25 - 4 = 21 = MaxWait + 1). So the
example was most likely worked out by hand assuming 103 kept waiting: a mistake in the document,
not in the rules. Good material for the discussion.

## If you have to explain it in five minutes

`Patient::priorityScore`, then `run` and the five phase functions in `er_sim.cpp`, then
`readInput` and `report`. That is the whole project; everything else is bookkeeping around them.
