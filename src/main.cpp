#include <iostream>
#include <string>
#include <vector>

#include "er_sim.h"

// Interactive mode: one snapshot per timestep, then wait for Enter. Silent mode prints nothing.
void UI::show(const ERSimulator& sim) {
    if (!interactive_) return;
    const auto printPatients = [](const std::vector<const Patient*>& list, bool withScore) {
        for (std::size_t i = 0; i < list.size(); ++i) {
            std::cout << (i ? " " : "") << 'P' << list[i]->pid;
            if (withScore) std::cout << ':' << static_cast<long>(list[i]->score + 0.5);
        }
    };
    std::cout << "\n=== TIMESTEP " << sim.tick() << "   active " << sim.activePatients() << "   waiting "
              << sim.waitingPatients() << " ===\nBays:";
    for (const auto& bay : sim.bays()) {
        std::cout << ' ' << bay->id << '[' << toText(bay->status);
        if (bay->status == BayStatus::Occupied) {
            std::cout << " P" << bay->patient->pid
                      << (bay->end >= 0 ? " ends " + std::to_string(bay->end) : " in tests");
        } else if (bay->status == BayStatus::Cleaning) {
            std::cout << " until " << bay->cleaningEnd;
        }
        std::cout << ']';
    }
    std::cout << "\nWaitlists:";
    for (const Zone zone : {Zone::RESUS, Zone::ACUTE, Zone::FAST}) {
        std::cout << ' ' << toText(zone) << '(';  printPatients(sim.waitlist(zone), true);  std::cout << ')';
    }
    std::cout << "  triage(";  printPatients(sim.triageWaiting(), false);  std::cout << ")\nStaff:";
    for (const auto* staffList : {&sim.nurses(), &sim.physicians()})
        for (const auto& staff : *staffList) std::cout << ' ' << staff->id << '[' << toText(staff->status) << ']';
    std::cout << "\nEvents:\n";
    if (sim.events().empty()) std::cout << "  (none)\n";
    for (const std::string& line : sim.events()) std::cout << "  " << line << '\n';
    std::cout << "Press Enter to continue...";  std::cout.flush();
    std::string ignored;  std::getline(std::cin, ignored);
}

int main(int argc, char** argv) {
    std::string inputPath, outputPath;  bool interactive = false;
    double alpha = 10.0;  int cleaning = 1;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-i" || arg == "--interactive") {
            interactive = true;
        } else if (arg == "--alpha" && i + 1 < argc) {
            alpha = std::stod(argv[++i]);
        } else if (arg == "--cleaning" && i + 1 < argc) {
            cleaning = std::stoi(argv[++i]);
        } else if (arg == "-h" || arg == "--help") {
            std::cout << "Usage: er_sim <input_file> [output_file] [--interactive] [--alpha N] [--cleaning N]\n"
                         "  --interactive  print every timestep and wait for Enter (default: silent)\n"
                         "  --alpha N      urgency points per escalation step (default 10)\n"
                         "  --cleaning N   timesteps a bay needs after a discharge (default 1)\n";
            return 0;
        } else if (inputPath.empty()) {
            inputPath = arg;
        } else if (outputPath.empty()) {
            outputPath = arg;
        } else {
            std::cerr << "error: unexpected argument '" << arg << "'\n";
            return 1;
        }
    }
    if (inputPath.empty()) {
        std::cerr << "error: no input file (try --help)\n";
        return 1;
    }
    try {
        IOManager::Input input = IOManager::readInput(inputPath);  UI ui(interactive);
        ERSimulator sim(input.config, std::move(input.events), alpha, cleaning, &ui);  sim.run();
        const std::string text = IOManager::report(sim.completed(), sim.statistics());
        if (!outputPath.empty()) IOManager::write(outputPath, text);
        if (outputPath.empty() || interactive) std::cout << '\n' << text;
        for (const std::string& warning : sim.warnings()) std::cerr << "warning: " << warning << '\n';
    } catch (const std::exception& error) {
        std::cerr << "error: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
