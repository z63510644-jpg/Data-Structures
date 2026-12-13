#pragma once
// Hospital Emergency Room & Triage Flow Simulator - declarations.
#include <array>
#include <memory>
#include <queue>
#include <string>
#include <unordered_map>
#include <vector>
enum class Zone { RESUS, ACUTE, FAST };
enum class PatientStatus { WaitingTriage, InTriage, WaitingBay, InTreatment, InDiagnostics, Discharged, LeftLWBS };
enum class BayStatus { Free, Occupied, Cleaning };
enum class StaffStatus { Available, Busy, OnBreak };
const char* toText(Zone zone);  const char* toText(PatientStatus status);
const char* toText(BayStatus status);  const char* toText(StaffStatus status);
int zoneIndex(Zone zone);
struct Config {  // the first line of the input file
    int resusBays = 0, acuteBays = 0, fastBays = 0, nurses = 0, physicians = 0;
    int escalationThreshold = 1, breakInterval = 0, breakDuration = 0;
    int bayCount(Zone zone) const;
};
struct Patient {  // queues, bays and clinicians only hold pointers to these objects
    int pid = 0, esi = 0, initialEsi = 0, maxWait = 0, treatmentDuration = 0, at = 0;
    Zone zone = Zone::ACUTE;
    PatientStatus status = PatientStatus::WaitingTriage;
    int tt = -1, bt = -1, dt = -1;  // triage start, bay start, departure
    int diagTicks = 0, remaining = 0, diagEnd = -1, escalations = 0;
    double score = 0.0;  // PriorityScore, refreshed for every waiting patient each timestep
    bool gone() const { return status == PatientStatus::Discharged || status == PatientStatus::LeftLWBS; }
    int waitTime() const { return bt >= 0 ? bt - at : (dt >= 0 ? dt - at : 0); }
    int serviceTime() const {
        return status == PatientStatus::Discharged ? (tt >= 0 ? 2 : 0) + diagTicks + treatmentDuration : 0;
    }
    double priorityScore(int now, int threshold, double alpha) const;
};
struct Bay {
    std::string id;
    Zone zone = Zone::ACUTE;
    BayStatus status = BayStatus::Free;
    Patient* patient = nullptr;
    int end = -1;  // treatment finish timestep, -1 while the patient is in diagnostics
    int cleaningEnd = -1;
};
struct Clinician {
    std::string id;
    bool nurse = false;
    StaffStatus status = StaffStatus::Available;
    Patient* patient = nullptr;
    int end = -1, handled = 0, breakEnd = -1;
};

class ERSimulator;

// Abstract event: each A, D or L line becomes one object that runs itself on the simulator.
class Event {
public:
    explicit Event(int ts) : ts_(ts) {}
    virtual ~Event() = default;
    int ts() const { return ts_; }
    int seq() const { return seq_; }
    void setSeq(int seq) { seq_ = seq; }
    virtual void run(ERSimulator& sim) = 0;
private:
    int ts_;
    int seq_ = 0;
};
class ArrivalEvent : public Event {
public:
    ArrivalEvent(int ts, int pid, int esi, Zone zone, int maxWait, int treatmentDuration)
        : Event(ts), pid(pid), esi(esi), maxWait(maxWait), treatmentDuration(treatmentDuration), zone(zone) {}
    void run(ERSimulator& sim) override;
    int pid, esi, maxWait, treatmentDuration;
    Zone zone;
};
class DiagnosticEvent : public Event {
public:
    DiagnosticEvent(int ts, int pid, int tests) : Event(ts), pid(pid), tests(tests) {}
    void run(ERSimulator& sim) override;
    int pid, tests;
};
class LeaveEvent : public Event {
public:
    LeaveEvent(int ts, int pid) : Event(ts), pid(pid) {}
    void run(ERSimulator& sim) override;
    int pid;
};

// Waitlist order: highest score first, then earlier arrival, then smaller PID.
struct WaitOrder {
    bool operator()(const Patient* a, const Patient* b) const {
        if (a->score != b->score) return a->score < b->score;
        return a->at != b->at ? a->at > b->at : a->pid > b->pid;
    }
};

// Event queue order: earliest timestep first, then input order.
struct EventOrder {
    bool operator()(const Event* a, const Event* b) const {
        return a->ts() != b->ts() ? a->ts() > b->ts() : a->seq() > b->seq();
    }
};
struct Stats {
    int time = 0, arrivals = 0, discharged = 0, lwbs = 0, escalated = 0;
    int byEsi[6] = {}, waited[6] = {};
    double avgWait = 0.0, avgWaitByEsi[6] = {}, avgService = 0.0;
    double bayUse[3] = {}, bayUseAll = 0.0, nurseUse = 0.0, doctorUse = 0.0, lwbsRate = 0.0;
};

// Console output: interactive prints a snapshot of every timestep, silent prints nothing.
class UI {
public:
    explicit UI(bool interactive) : interactive_(interactive) {}
    void show(const ERSimulator& sim);
private:
    bool interactive_;
};

class ERSimulator {
public:
    ERSimulator(const Config& config, std::vector<std::unique_ptr<Event>> events, double alpha, int cleaning, UI* ui);
    void run();
    void arrive(const ArrivalEvent& event);  // the three entry points the events call
    void startDiagnostics(int pid, int tests);  void explicitLeave(int pid);
    // read-only view for the UI, the report writer and the tests
    int tick() const { return tick_; }  const Config& config() const { return config_; }
    double alpha() const { return alpha_; }  const std::vector<std::string>& warnings() const { return warnings_; }
    const std::vector<std::unique_ptr<Bay>>& bays() const { return bays_; }
    const std::vector<std::unique_ptr<Clinician>>& nurses() const { return nurses_; }
    const std::vector<std::unique_ptr<Clinician>>& physicians() const { return physicians_; }
    const std::vector<std::string>& events() const { return stepEvents_; }
    const std::vector<Patient*>& completed() const { return completed_; }
    std::vector<const Patient*> waitlist(Zone zone) const;  std::vector<const Patient*> triageWaiting() const;
    int activePatients() const;  int waitingPatients() const;  Stats statistics() const;
private:
    void completions();  // phase 1: what finishes now
    void events();       // phase 2: A, D and L lines
    void escalation();   // phase 3: scores and escalation
    void assignments();  // phase 4: nurses, then bays
    void walkouts();     // phase 5: MaxWait
    void recordUsage();  bool finished() const;
    void discharge(Bay& bay);  void walkout(Patient& patient, const std::string& reason);
    void releaseStaff(Clinician& staff);  Patient* nextTriagePatient();
    std::pair<Patient*, Bay*> pickBay();  Bay* bayFor(const Patient& patient);  Bay* freeBay(Zone zone);
    Clinician* freeStaff(std::vector<std::unique_ptr<Clinician>>& staff);
    Clinician* clinicianHolding(const Patient* patient);  Bay* bayHolding(const Patient* patient);
    void log(const std::string& message);  void log(int pid, const std::string& message);
    void warn(const std::string& message);
    Config config_;
    double alpha_;
    int cleaning_;
    UI* ui_;
    int tick_ = 0, totalTime_ = 0;
    std::vector<std::unique_ptr<Event>> events_;  // owns the parsed events
    std::priority_queue<Event*, std::vector<Event*>, EventOrder> eventQueue_;
    std::unordered_map<int, Patient*> patients_;         // PID -> patient, O(1) for D and L
    std::vector<std::unique_ptr<Patient>> patientPool_;  // owns every patient
    std::vector<Patient*> completed_;                    // discharged and walkout records
    std::queue<Patient*> triageQueue_;                   // FIFO triage queue
    std::array<std::priority_queue<Patient*, std::vector<Patient*>, WaitOrder>, 3> waitlists_;
    std::vector<std::unique_ptr<Bay>> bays_;
    std::vector<std::unique_ptr<Clinician>> nurses_, physicians_;
    std::vector<Patient*> inDiagnostics_;
    std::vector<std::string> stepEvents_, warnings_;
    int bayTicks_[3] = {0, 0, 0}, nurseTicks_ = 0, doctorTicks_ = 0, escalated_ = 0;
};

// Reads the input file and writes the report (records + statistics).
class IOManager {
public:
    struct Input { Config config; std::vector<std::unique_ptr<Event>> events; };
    static Input readInput(const std::string& path);  // throws std::runtime_error with a line number
    static std::string report(const std::vector<Patient*>& records, const Stats& stats);
    static void write(const std::string& path, const std::string& text);
};
