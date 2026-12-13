#include "er_sim.h"

#include <algorithm>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>

namespace {
constexpr int kTriageTicks = 2;    // a nurse needs 2 timesteps per assessment
constexpr int kMaxTicks = 100000;  // safety stop so a broken input cannot loop forever
const Zone kZones[3] = {Zone::RESUS, Zone::ACUTE, Zone::FAST};

std::string p(int pid) { return "P" + std::to_string(pid); }
std::string n(int value) { return std::to_string(value); }
std::string fixed2(double value) {
    std::ostringstream out;  out << std::fixed << std::setprecision(2) << value;
    return out.str();
}
}  // namespace

const char* toText(Zone zone) { return zone == Zone::RESUS ? "RESUS" : (zone == Zone::ACUTE ? "ACUTE" : "FAST"); }
const char* toText(PatientStatus status) {
    static const char* names[] = {"Waiting_Triage", "In_Triage", "Waiting_Bay", "In_Treatment",
                                  "In_Diagnostics", "Discharged", "Left_LWBS"};
    return names[static_cast<int>(status)];
}
const char* toText(BayStatus status) {
    static const char* names[] = {"Free", "Occupied", "Cleaning"};
    return names[static_cast<int>(status)];
}
const char* toText(StaffStatus status) {
    static const char* names[] = {"Available", "Busy", "On_Break"};
    return names[static_cast<int>(status)];
}
int zoneIndex(Zone zone) { return zone == Zone::RESUS ? 0 : (zone == Zone::ACUTE ? 1 : 2); }
int Config::bayCount(Zone zone) const {
    return zone == Zone::RESUS ? resusBays : (zone == Zone::ACUTE ? acuteBays : fastBays);
}

// PriorityScore = (6 - ESI) * 100 + alpha * floor((now - AT) / EscalationThreshold).
// One ESI level is worth 100 points, so the acuity order is built into the score. Every
// EscalationThreshold timesteps of waiting adds alpha points, which is how a low-acuity patient
// who waited a long time overtakes a higher one (alpha = 10: ten steps to gain one level).
double Patient::priorityScore(int now, int escalationThreshold, double alpha) const {
    const int threshold = escalationThreshold > 0 ? escalationThreshold : 1;  const int waited = now - at;
    return (6 - esi) * 100.0 + alpha * (waited > 0 ? waited / threshold : 0);
}

void ArrivalEvent::run(ERSimulator& sim) { sim.arrive(*this); }
void DiagnosticEvent::run(ERSimulator& sim) { sim.startDiagnostics(pid, tests); }
void LeaveEvent::run(ERSimulator& sim) { sim.explicitLeave(pid); }

ERSimulator::ERSimulator(const Config& config, std::vector<std::unique_ptr<Event>> events, double alpha,
                         int cleaning, UI* ui)
    : config_(config), alpha_(alpha), cleaning_(cleaning), ui_(ui), events_(std::move(events)) {
    int bayNumber[3] = {0, 0, 0};
    for (const Zone zone : kZones) {
        for (int i = 0; i < config.bayCount(zone); ++i) {
            auto bay = std::make_unique<Bay>();
            bay->zone = zone;  bay->id = std::string(toText(zone)) + "-" + n(++bayNumber[zoneIndex(zone)]);
            bays_.push_back(std::move(bay));
        }
    }
    const auto addStaff = [this](int count, bool nurse, const char* prefix, auto& into) {
        for (int i = 0; i < count; ++i) {
            auto member = std::make_unique<Clinician>();
            member->nurse = nurse;  member->id = std::string(prefix) + "-" + n(i + 1);
            into.push_back(std::move(member));
        }
    };
    addStaff(config.nurses, true, "NURSE", nurses_);  addStaff(config.physicians, false, "PHYS", physicians_);
    int sequence = 0;
    for (auto& event : events_) event->setSeq(++sequence), eventQueue_.push(event.get());
}

void ERSimulator::run() {
    while (!finished()) {
        if (tick_ >= kMaxTicks) {
            warn("stopped at the safety limit of " + n(kMaxTicks) + " timesteps");  break;
        }
        ++tick_;  stepEvents_.clear();
        completions();  // phase 1
        events();       // phase 2
        escalation();   // phase 3
        assignments();  // phase 4
        walkouts();     // phase 5
        recordUsage();
        if (ui_ != nullptr) ui_->show(*this);
    }
    totalTime_ = tick_;
    std::sort(completed_.begin(), completed_.end(),
              [](const Patient* a, const Patient* b) { return a->dt != b->dt ? a->dt < b->dt : a->pid < b->pid; });
}

bool ERSimulator::finished() const {
    if (!eventQueue_.empty()) return false;
    for (const auto& entry : patients_) if (!entry.second->gone()) return false;
    return true;
}

// Phase 1 - completions(): everything that finishes at this timestep. A finished triage puts the
// patient on the zone waitlist, a finished treatment discharges it, a finished test restarts the
// paused treatment. Resources freed here are handed out again in phase 4 of the same timestep,
// which is why this phase runs first.
void ERSimulator::completions() {
    for (auto* staffList : {&nurses_, &physicians_}) {
        for (auto& staff : *staffList) {
            if (staff->status != StaffStatus::OnBreak || staff->breakEnd > tick_) continue;
            staff->status = StaffStatus::Available;  staff->breakEnd = -1;  log(staff->id + " back from break");
        }
    }
    for (auto& nurse : nurses_) {
        if (nurse->patient == nullptr || nurse->end != tick_) continue;
        Patient& patient = *nurse->patient;  patient.status = PatientStatus::WaitingBay;
        patient.score = patient.priorityScore(tick_, config_.escalationThreshold, alpha_);
        waitlists_[zoneIndex(patient.zone)].push(&patient);
        log(patient.pid, "TRIAGE DONE by " + nurse->id + " -> " + toText(patient.zone) + " waitlist");
        releaseStaff(*nurse);
    }
    std::vector<Patient*> stillTesting;
    for (Patient* patient : inDiagnostics_) {
        if (patient->diagEnd != tick_) {
            stillTesting.push_back(patient);  continue;
        }
        Bay* bay = bayHolding(patient);  Clinician* physician = clinicianHolding(patient);
        patient->status = PatientStatus::InTreatment;
        if (bay != nullptr) bay->end = tick_ + patient->remaining;
        if (physician != nullptr && bay != nullptr) physician->end = bay->end;
        log(patient->pid, "DIAG DONE resumes in " + (bay ? bay->id : "?") + ", ends " + n(bay ? bay->end : -1));
    }
    inDiagnostics_.swap(stillTesting);
    for (auto& bay : bays_) {
        if (bay->status == BayStatus::Occupied && bay->end == tick_ && bay->patient != nullptr &&
            bay->patient->status == PatientStatus::InTreatment) {
            discharge(*bay);
        } else if (bay->status == BayStatus::Cleaning && bay->cleaningEnd == tick_) {
            bay->status = BayStatus::Free;  bay->cleaningEnd = -1;  log(bay->id + " cleaned");
        }
    }
}

// Phase 2 - events(): the A, D and L lines stamped with this timestep, taken from the event
// priority queue in (timestamp, input order) order. Each one calls back into the simulator.
void ERSimulator::events() {
    while (!eventQueue_.empty() && eventQueue_.top()->ts() <= tick_) {
        Event* event = eventQueue_.top();  eventQueue_.pop();
        if (event->ts() < tick_) warn("late event at TS " + n(event->ts()));
        event->run(*this);
    }
}

// Phase 3 - escalation(): refresh the score of every waiting patient and count escalation steps.
// std::priority_queue cannot be re-keyed, so each waitlist is drained and refilled; the new order
// is what phase 4 then reads.
void ERSimulator::escalation() {
    const int threshold = config_.escalationThreshold > 0 ? config_.escalationThreshold : 1;
    for (const Zone zone : kZones) {
        auto& queue = waitlists_[zoneIndex(zone)];  std::vector<Patient*> waiting;
        while (!queue.empty()) waiting.push_back(queue.top()), queue.pop();
        for (Patient* patient : waiting) {
            if (patient->status == PatientStatus::WaitingBay) {
                patient->score = patient->priorityScore(tick_, threshold, alpha_);
                const int steps = (tick_ - patient->at) / threshold;
                if (steps > patient->escalations) {
                    if (patient->escalations == 0) ++escalated_;
                    patient->escalations = steps;
                    log(patient->pid, "ESCALATION score " + n(static_cast<int>(patient->score + 0.5)));
                }
            }
            queue.push(patient);
        }
    }
}

// Phase 4 - assignments(): free triage nurses take the FIFO triage queue; then each free physician
// takes the best waiting patient that has a usable bay (pickBay handles the ESI 1 overflow into
// ACUTE). One patient per free physician per timestep.
void ERSimulator::assignments() {
    while (Clinician* nurse = freeStaff(nurses_)) {
        Patient* patient = nextTriagePatient();
        if (patient == nullptr) break;
        patient->tt = tick_;  patient->status = PatientStatus::InTriage;
        nurse->patient = patient;  nurse->end = tick_ + kTriageTicks;
        nurse->status = StaffStatus::Busy;  log(patient->pid, "TRIAGE by " + nurse->id + ", ends " + n(nurse->end));
    }
    while (Clinician* physician = freeStaff(physicians_)) {
        const std::pair<Patient*, Bay*> picked = pickBay();
        if (picked.first == nullptr) break;
        Patient& patient = *picked.first;  Bay& bay = *picked.second;
        patient.bt = tick_;  patient.status = PatientStatus::InTreatment;
        patient.remaining = patient.treatmentDuration;  bay.status = BayStatus::Occupied;
        bay.patient = &patient;  bay.end = tick_ + patient.treatmentDuration;
        physician->patient = &patient;  physician->end = bay.end;  physician->status = StaffStatus::Busy;
        log(patient.pid, "BAY ESI" + n(patient.esi) + " -> " + bay.id + " with " + physician->id + ", WT " +
                             n(patient.waitTime()) + ", ends " + n(bay.end));
    }
}

// Phase 5 - walkouts(): patients still waiting after the assignment phase, and past MaxWait, leave
// without being seen (WT = DT - AT, ST = 0). ESI 1 and 2 are never allowed to walk out.
void ERSimulator::walkouts() {
    for (const Zone zone : kZones) {
        auto& queue = waitlists_[zoneIndex(zone)];  std::vector<Patient*> keeping;
        while (!queue.empty()) {
            Patient* patient = queue.top();  queue.pop();
            if (patient->status != PatientStatus::WaitingBay) continue;
            if (patient->esi > 2 && tick_ - patient->at > patient->maxWait) {
                walkout(*patient, "MaxWait " + n(patient->maxWait));  continue;
            }
            keeping.push_back(patient);
        }
        for (Patient* patient : keeping) queue.push(patient);
    }
    std::queue<Patient*> keepingTriage;
    while (!triageQueue_.empty()) {
        Patient* patient = triageQueue_.front();  triageQueue_.pop();
        if (patient->status != PatientStatus::WaitingTriage) continue;
        if (patient->esi > 2 && tick_ - patient->at > patient->maxWait) {
            walkout(*patient, "MaxWait " + n(patient->maxWait));  continue;
        }
        keepingTriage.push(patient);
    }
    triageQueue_ = keepingTriage;
}

void ERSimulator::arrive(const ArrivalEvent& event) {
    if (patients_.count(event.pid) > 0) {
        warn("duplicate PID " + n(event.pid) + " ignored");  return;
    }
    auto patient = std::make_unique<Patient>();
    patient->pid = event.pid;  patient->esi = patient->initialEsi = event.esi;
    patient->zone = event.zone;  patient->maxWait = event.maxWait;
    patient->treatmentDuration = patient->remaining = event.treatmentDuration;  patient->at = tick_;
    Patient* raw = patient.get();  patientPool_.push_back(std::move(patient));  patients_[raw->pid] = raw;
    if (raw->esi == 1) {  // ESI 1 bypasses triage and goes straight to its zone waitlist
        raw->status = PatientStatus::WaitingBay;
        raw->score = raw->priorityScore(tick_, config_.escalationThreshold, alpha_);
        waitlists_[zoneIndex(raw->zone)].push(raw);
        log(raw->pid, std::string("ARRIVE ESI1 ") + toText(raw->zone) + " -> waitlist (no triage)");
    } else {
        raw->status = PatientStatus::WaitingTriage;  triageQueue_.push(raw);
        log(raw->pid, "ARRIVE ESI" + n(raw->esi) + " " + toText(raw->zone) + " -> triage queue");
    }
}

void ERSimulator::startDiagnostics(int pid, int tests) {
    auto found = patients_.find(pid);
    if (found == patients_.end()) return warn("diagnostic event for unknown patient " + p(pid));
    Patient& patient = *found->second;  Bay* bay = bayHolding(&patient);
    if (patient.status != PatientStatus::InTreatment || bay == nullptr || bay->end <= tick_) {
        return warn("diagnostic event ignored for " + p(pid) + " (" + toText(patient.status) + ")");
    }
    patient.remaining = bay->end - tick_;  // treatment timesteps left when the tests start
    patient.diagTicks += tests;  patient.diagEnd = tick_ + tests;  patient.status = PatientStatus::InDiagnostics;
    bay->end = -1;  // the bay stays reserved, the treatment timer pauses
    if (Clinician* physician = clinicianHolding(&patient)) physician->end = -1;
    inDiagnostics_.push_back(&patient);
    log(pid, "DIAG " + n(tests) + " ticks, holds " + bay->id + ", " + n(patient.remaining) + " treatment ticks left");
}

void ERSimulator::explicitLeave(int pid) {
    auto found = patients_.find(pid);
    if (found == patients_.end()) return warn("leave event for unknown patient " + p(pid));
    Patient& patient = *found->second;
    if (patient.status == PatientStatus::WaitingTriage || patient.status == PatientStatus::WaitingBay) {
        walkout(patient, "leave event");
    } else if (patient.status == PatientStatus::InTriage) {
        if (Clinician* nurse = clinicianHolding(&patient)) {
            nurse->patient = nullptr;  nurse->end = -1;  nurse->status = StaffStatus::Available;
        }
        walkout(patient, "leave event during triage");
    } else {
        warn("leave event ignored for " + p(pid) + " (" + toText(patient.status) + ")");
    }
}

void ERSimulator::discharge(Bay& bay) {
    Patient& patient = *bay.patient;  patient.status = PatientStatus::Discharged;
    patient.dt = tick_;  completed_.push_back(&patient);  bay.patient = nullptr;  bay.end = -1;
    bay.status = cleaning_ > 0 ? BayStatus::Cleaning : BayStatus::Free;
    bay.cleaningEnd = cleaning_ > 0 ? tick_ + cleaning_ : -1;
    if (Clinician* physician = clinicianHolding(&patient)) releaseStaff(*physician);
    log(patient.pid, "DISCHARGE from " + bay.id + ", WT " + n(patient.waitTime()) + ", ST " + n(patient.serviceTime()));
}

void ERSimulator::walkout(Patient& patient, const std::string& reason) {
    patient.status = PatientStatus::LeftLWBS;  patient.dt = tick_;  completed_.push_back(&patient);
    log(patient.pid, "LWBS after " + n(patient.dt - patient.at) + " ticks (" + reason + ")");
}

void ERSimulator::releaseStaff(Clinician& staff) {
    staff.patient = nullptr;  staff.end = -1;  staff.status = StaffStatus::Available;  ++staff.handled;
    if (config_.breakInterval > 0 && config_.breakDuration > 0 && staff.handled % config_.breakInterval == 0) {
        staff.status = StaffStatus::OnBreak;  staff.breakEnd = tick_ + config_.breakDuration;
        log(staff.id + " on break until " + n(staff.breakEnd));
    }
}

Patient* ERSimulator::nextTriagePatient() {
    while (!triageQueue_.empty()) {
        Patient* patient = triageQueue_.front();  triageQueue_.pop();
        if (patient->status == PatientStatus::WaitingTriage) return patient;
    }
    return nullptr;
}

std::pair<Patient*, Bay*> ERSimulator::pickBay() {
    std::vector<Patient*> heads;
    for (const Zone zone : kZones) {
        auto& queue = waitlists_[zoneIndex(zone)];
        while (!queue.empty() && queue.top()->status != PatientStatus::WaitingBay) queue.pop();
        if (!queue.empty()) heads.push_back(queue.top());
    }
    std::sort(heads.begin(), heads.end(), [](const Patient* a, const Patient* b) { return WaitOrder{}(b, a); });
    for (Patient* patient : heads) {
        Bay* bay = bayFor(*patient);
        if (bay == nullptr) continue;
        waitlists_[zoneIndex(patient->zone)].pop();
        return {patient, bay};
    }
    return {nullptr, nullptr};
}

Bay* ERSimulator::bayFor(const Patient& patient) {
    Bay* bay = freeBay(patient.zone);
    if (bay == nullptr && patient.esi == 1 && patient.zone == Zone::RESUS) {
        bay = freeBay(Zone::ACUTE);  // ESI 1 overflow rule
        if (bay != nullptr) log(patient.pid, "OVERFLOW ESI1 -> " + bay->id);
    }
    return bay;
}

Bay* ERSimulator::freeBay(Zone zone) {
    for (auto& bay : bays_) if (bay->zone == zone && bay->status == BayStatus::Free) return bay.get();
    return nullptr;
}

Clinician* ERSimulator::freeStaff(std::vector<std::unique_ptr<Clinician>>& staff) {
    for (auto& member : staff) if (member->status == StaffStatus::Available) return member.get();
    return nullptr;
}

Clinician* ERSimulator::clinicianHolding(const Patient* patient) {
    for (auto* staffList : {&nurses_, &physicians_}) {
        for (auto& member : *staffList) {
            if (member->patient == patient) return member.get();
        }
    }
    return nullptr;
}

Bay* ERSimulator::bayHolding(const Patient* patient) {
    for (auto& bay : bays_) if (bay->patient == patient) return bay.get();
    return nullptr;
}

void ERSimulator::recordUsage() {
    for (auto& bay : bays_) if (bay->status == BayStatus::Occupied) ++bayTicks_[zoneIndex(bay->zone)];
    for (auto* staffList : {&nurses_, &physicians_})
        for (auto& member : *staffList)
            if (member->status == StaffStatus::Busy) (member->nurse ? nurseTicks_ : doctorTicks_) += 1;
}

std::vector<const Patient*> ERSimulator::waitlist(Zone zone) const {
    std::vector<const Patient*> out;
    auto copy = waitlists_[zoneIndex(zone)];  // a priority_queue has no iterators
    while (!copy.empty()) {
        if (copy.top()->status == PatientStatus::WaitingBay) out.push_back(copy.top());
        copy.pop();
    }
    std::sort(out.begin(), out.end(), [](const Patient* a, const Patient* b) { return WaitOrder{}(b, a); });
    return out;
}

std::vector<const Patient*> ERSimulator::triageWaiting() const {
    std::vector<const Patient*> out;  auto copy = triageQueue_;
    while (!copy.empty()) {
        if (copy.front()->status == PatientStatus::WaitingTriage) out.push_back(copy.front());
        copy.pop();
    }
    return out;
}

int ERSimulator::activePatients() const {
    int count = 0;
    for (const auto& entry : patients_) count += entry.second->gone() ? 0 : 1;
    return count;
}

int ERSimulator::waitingPatients() const {
    int count = static_cast<int>(triageWaiting().size());
    for (const Zone zone : kZones) count += static_cast<int>(waitlist(zone).size());
    return count;
}

Stats ERSimulator::statistics() const {
    Stats stats;  stats.time = totalTime_;
    stats.arrivals = static_cast<int>(patients_.size());  long totalWait = 0, totalService = 0;
    for (const Patient* patient : completed_) {
        ++stats.byEsi[patient->initialEsi];  totalWait += patient->waitTime();
        stats.avgWaitByEsi[patient->initialEsi] += patient->waitTime();  ++stats.waited[patient->initialEsi];
        if (patient->status == PatientStatus::Discharged) {
            ++stats.discharged;  totalService += patient->serviceTime();
        } else {
            ++stats.lwbs;
        }
    }
    const int departed = static_cast<int>(completed_.size());
    stats.avgWait = departed > 0 ? static_cast<double>(totalWait) / departed : 0.0;
    for (int esi = 1; esi <= 5; ++esi) {
        if (stats.waited[esi] > 0) stats.avgWaitByEsi[esi] /= stats.waited[esi];
    }
    stats.avgService = stats.discharged > 0 ? static_cast<double>(totalService) / stats.discharged : 0.0;
    int bayTicks = 0, bayCount = 0;
    for (const Zone zone : kZones) {
        const int index = zoneIndex(zone), count = config_.bayCount(zone);
        bayCount += count;  bayTicks += bayTicks_[index];
        stats.bayUse[index] = count > 0 && totalTime_ > 0 ? 100.0 * bayTicks_[index] / (count * totalTime_) : 0.0;
    }
    stats.bayUseAll = bayCount > 0 && totalTime_ > 0 ? 100.0 * bayTicks / (bayCount * totalTime_) : 0.0;
    stats.nurseUse = nurses_.empty() || totalTime_ == 0 ? 0.0 : 100.0 * nurseTicks_ / (nurses_.size() * totalTime_);
    stats.doctorUse =
        physicians_.empty() || totalTime_ == 0 ? 0.0 : 100.0 * doctorTicks_ / (physicians_.size() * totalTime_);
    stats.escalated = escalated_;  stats.lwbsRate = departed > 0 ? 100.0 * stats.lwbs / departed : 0.0;
    return stats;
}

void ERSimulator::log(const std::string& message) { stepEvents_.push_back(message); }
void ERSimulator::log(int pid, const std::string& message) { stepEvents_.push_back(p(pid) + " " + message); }
void ERSimulator::warn(const std::string& message) { warnings_.push_back("TS " + n(tick_) + ": " + message); }

namespace {
int toInt(const std::string& text, int line, const std::string& field) {
    try {
        std::size_t used = 0;  const int value = std::stoi(text, &used);
        if (used == text.size()) return value;
    } catch (const std::exception&) {
    }
    throw std::runtime_error("line " + std::to_string(line) + ": " + field + " must be an integer, got '" + text + "'");
}
Zone toZone(const std::string& text, int line) {
    if (text == "RESUS") return Zone::RESUS;
    if (text == "ACUTE") return Zone::ACUTE;
    if (text == "FAST") return Zone::FAST;
    throw std::runtime_error("line " + std::to_string(line) + ": unknown zone '" + text + "'");
}
std::vector<std::string> split(const std::string& line) {
    std::vector<std::string> tokens;  std::istringstream stream(line);
    for (std::string token; stream >> token;) tokens.push_back(token);
    return tokens;
}
std::string fail(int line, const std::string& message) { return "line " + std::to_string(line) + ": " + message; }
}  // namespace

IOManager::Input IOManager::readInput(const std::string& path) {
    std::ifstream file(path);
    if (!file) throw std::runtime_error("cannot open input file: " + path);
    std::vector<std::vector<std::string>> rows;
    for (std::string raw; std::getline(file, raw);) {
        if (const std::size_t comment = raw.find('#'); comment != std::string::npos) raw.resize(comment);
        if (std::vector<std::string> tokens = split(raw); !tokens.empty()) rows.push_back(tokens);
    }
    if (rows.empty() || rows[0].size() < 9) {
        throw std::runtime_error("line 1: the header needs 9 numbers: N_Resus N_Acute N_FastTrack N_Nurses "
                                 "N_Physicians EscalationThreshold BreakInterval BreakDuration M");
    }
    Input input;  Config& cfg = input.config;  const std::vector<std::string>& header = rows[0];
    cfg.resusBays = toInt(header[0], 1, "N_Resus");  cfg.acuteBays = toInt(header[1], 1, "N_Acute");
    cfg.fastBays = toInt(header[2], 1, "N_FastTrack");  cfg.nurses = toInt(header[3], 1, "N_Nurses");
    cfg.physicians = toInt(header[4], 1, "N_Physicians");
    cfg.escalationThreshold = toInt(header[5], 1, "EscalationThreshold");
    cfg.breakInterval = toInt(header[6], 1, "BreakInterval");
    cfg.breakDuration = toInt(header[7], 1, "BreakDuration");  const int eventCount = toInt(header[8], 1, "M");
    if (cfg.resusBays < 0 || cfg.acuteBays < 0 || cfg.fastBays < 0 || cfg.nurses < 0 || cfg.physicians < 0 ||
        cfg.breakInterval < 0 || cfg.breakDuration < 0 || cfg.escalationThreshold <= 0) {
        throw std::runtime_error(fail(1, "counts cannot be negative and EscalationThreshold must be positive"));
    }
    if (eventCount < 0 || static_cast<int>(rows.size()) - 1 < eventCount) {
        throw std::runtime_error(fail(1, "the file does not hold the M events the header announces"));
    }
    for (int i = 0; i < eventCount; ++i) {
        const std::vector<std::string>& row = rows[static_cast<std::size_t>(i) + 1];  const int line = i + 2;
        const int ts = row.size() > 1 ? toInt(row[1], line, "TS") : 0;
        const int pid = row.size() > 2 ? toInt(row[2], line, "PID") : 0;
        if (row[0] == "A") {
            if (row.size() != 7) throw std::runtime_error(fail(line, "arrival needs: A TS PID ESI Zone MaxWait TD"));
            const int esi = toInt(row[3], line, "ESI"), maxWait = toInt(row[5], line, "MaxWait");
            const int td = toInt(row[6], line, "TD");  const Zone zone = toZone(row[4], line);
            if (pid <= 0 || esi < 1 || esi > 5 || ts < 1 || maxWait < 0 || td <= 0) {
                throw std::runtime_error(fail(line, "arrival needs PID>0, ESI 1..5, TS>=1, MaxWait>=0, TD>0"));
            }
            input.events.push_back(std::make_unique<ArrivalEvent>(ts, pid, esi, zone, maxWait, td));
        } else if (row[0] == "D") {
            if (row.size() != 4) throw std::runtime_error(fail(line, "diagnostic needs: D TS PID TestDuration"));
            const int tests = toInt(row[3], line, "TestDuration");
            if (ts < 1 || tests <= 0) throw std::runtime_error(fail(line, "diagnostic needs TS>=1 and TestDuration>0"));
            input.events.push_back(std::make_unique<DiagnosticEvent>(ts, pid, tests));
        } else if (row[0] == "L") {
            if (row.size() != 3) throw std::runtime_error(fail(line, "leave needs: L TS PID"));
            if (ts < 1) throw std::runtime_error(fail(line, "TS must be at least 1"));
            input.events.push_back(std::make_unique<LeaveEvent>(ts, pid));
        } else {
            throw std::runtime_error(fail(line, "unknown event code '" + row[0] + "' (expected A, D or L)"));
        }
    }
    return input;
}

std::string IOManager::report(const std::vector<Patient*>& records, const Stats& stats) {
    std::ostringstream out;
    for (const Patient* patient : records) {
        out << patient->dt << ' ' << patient->pid << ' ' << patient->initialEsi << ' ' << patient->at << ' '
            << patient->waitTime() << ' ' << patient->serviceTime() << ' ' << toText(patient->status) << '\n';
    }
    out << "\n---------------- AGGREGATE STATISTICS ----------------\n"
        << "Simulation time            : " << stats.time << " timesteps\n"
        << "Patients served            : " << stats.arrivals << " (Discharged " << stats.discharged << ", Left_LWBS "
        << stats.lwbs << ")\n"
        << "ESI breakdown              :";
    for (int esi = 1; esi <= 5; ++esi) out << " ESI" << esi << "=" << stats.byEsi[esi];
    out << "\nAverage WT                 : " << fixed2(stats.avgWait) << " timesteps\n"
        << "Average WT per ESI         :";
    for (int esi = 1; esi <= 5; ++esi) {
        out << " ESI" << esi << "=" << (stats.waited[esi] > 0 ? fixed2(stats.avgWaitByEsi[esi]) : "n/a");
    }
    out << "\nAverage ST (discharged)    : " << fixed2(stats.avgService) << " timesteps\n"
        << "Bay utilisation            : RESUS=" << fixed2(stats.bayUse[0]) << "% ACUTE=" << fixed2(stats.bayUse[1])
        << "% FAST=" << fixed2(stats.bayUse[2]) << "% overall=" << fixed2(stats.bayUseAll) << "%\n"
        << "Staff utilisation          : triage nurses=" << fixed2(stats.nurseUse)
        << "% physicians=" << fixed2(stats.doctorUse) << "%\n"
        << "Patients escalated by wait : " << stats.escalated << '\n'
        << "LWBS rate                  : " << fixed2(stats.lwbsRate) << "%\n";
    return out.str();
}

void IOManager::write(const std::string& path, const std::string& text) {
    std::ofstream file(path);
    if (!file) throw std::runtime_error("cannot write output file: " + path);
    file << text;
}
