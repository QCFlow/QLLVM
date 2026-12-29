/*
 * This code is part of QLLVM.
 *
 * (C) Copyright QCFlow 2026.
 *
 * This code is licensed under the Apache License, Version 2.0. You may
 * obtain a copy of this license in the LICENSE file in the root directory
 * of this source tree or at https://www.apache.org/licenses/LICENSE-2.0.
 *
 * Any modifications or derivative works of this code must retain this
 * copyright notice, and modified files need to carry a notice indicating
 * that they have been altered from the originals.
 */

/*******************************************************************************
 * qllvm-compile: QASM -> MLIR -> LLVM IR -> backend
 * Quantum program compiler. Delegates to CompilationPipeline for compilation logic.
 *******************************************************************************/

#include "CompilationPipeline.hpp"
#include "optimizations/utils/approximation_budget.hpp"
#include <fstream>
#include <iomanip>
#include "backends/lqcloud/LqcloudCalib.hpp"
#include "qllvm/passes/DeviceNoise.hpp"
#include "qllvm/passes/SabreOptions.hpp"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/Signals.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/TargetSelect.h"
#include "mlir/IR/AsmState.h"
#include "mlir/IR/MLIRContext.h"
#include "mlir/Pass/PassManager.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <sstream>

namespace cl = llvm::cl;

static cl::opt<std::string> inputFilename(
    cl::Positional, cl::desc("<input openqasm file>"), cl::init("-"),
    cl::value_desc("filename"));

static cl::opt<std::string> qpu("qpu", cl::desc("The quantum coprocessor to compile to."));
static cl::opt<std::string> qrt("qrt", cl::desc("The quantum execution mode: ftqc or nisq."));
static cl::opt<std::string> shots("shots", cl::desc("The number of shots for nisq mode execution."));
static cl::opt<std::string> input_backend("input-backend", cl::desc("The input backend."));
#ifndef ZHUYU
static cl::opt<std::string> placement(
    "placement", cl::desc("The placement strategy: default or sabre-swap."));
#endif
static cl::opt<bool> noEntryPoint("no-entrypoint",
                                  cl::desc("Do not add main() to compiled output."));
static cl::opt<bool> mlir_quantum_opt("q-optimize",
                                      cl::desc("Turn on MLIR-level quantum instruction optimizations."));
static cl::opt<std::string> mlir_specified_func_name(
    "internal-func-name", cl::desc("qllvm provided function name"));
static cl::opt<bool> verbose_error("verbose-error",
                                   cl::desc("Printout the full MLIR Module on error."));
static cl::opt<bool> print_final_submission(
    "print-final-submission", cl::desc("Print the final quantum program representation for backend submission."));
static cl::opt<bool> OptLevelO0("O0", cl::desc("Optimization level 0. Similar to clang -O0."));
static cl::opt<bool> OptLevelO1("O1", cl::desc("Optimization level 1. Similar to clang -O1."));
static cl::opt<bool> EmitMLIR("emitmlir", cl::desc("Print MLIR"));
static cl::opt<bool> EmitQIR("emitqir", cl::desc("Print QIR"));
static cl::opt<bool> TraceTimings("trace-timings",
    cl::desc("Print elapsed timestamps at compilation stages and optimization pass boundaries"));
static cl::opt<bool> EmitQASM(
    "emit-qasm", cl::desc("Emit OpenQASM from QIR (alias for -emit-backend=qasm-backend)"));
static cl::opt<std::string> EmitBackend(
    "emit-backend", cl::desc("Emit code via named backend (e.g. qasm-backend)"), cl::value_desc("name"));
static cl::opt<std::string> OutputQASM(
    "output-qasm", cl::desc("Output file path for -emit-qasm (deprecated, use -output-path)"),
    cl::value_desc("file"));
static cl::opt<std::string> OutputPath("output-path",
                                       cl::desc("Output file path for -emit-backend"),
                                       cl::value_desc("file"));
static cl::opt<std::string> OutputLl("output-ll",
                                     cl::desc("Output path for LLVM IR (.ll) when not using -emit-backend (for hybrid linking)"),
                                     cl::value_desc("file"));
static cl::opt<bool> circuit_state("circuit-state",
                                   cl::desc("Print the circuit state (depth, gate count)."));
static cl::opt<bool> pass_count("pass-count", cl::desc("Print the count of every pass."));
static cl::opt<bool> syn_opt("syn-opt", cl::desc("The switch of synthesis_optimization."));
static cl::opt<bool> pass_effect("pass-effect", cl::desc("The optimization effect of pass."));
static cl::opt<bool> random_seq("random_seq", cl::desc("Use random pass sequences to compile."));
static cl::opt<std::string> customPassSequence(
    "customPassSequence", cl::desc("This file stores pass sequence."), cl::value_desc("file name"));
static cl::opt<std::string> basicgate("basicgate", cl::desc("The set of basicgate."),
                                     cl::value_desc("basicgate"));
static cl::opt<bool> mlir_debug_dialect_conversion(
    "debug-dialect-conversion",
    cl::desc("Debug the execution of the dialect conversion framework."));
static cl::opt<std::string> sabre_coupling_map(
    "sabre-coupling-map",
    cl::desc("SABRE coupling graph. 'auto' reads undirected edges from -pulse-calib coupler_metrics. Otherwise semicolon-separated edges, e.g. '0,1;1,2'."),
    cl::value_desc("auto|edges"));
static cl::opt<std::string> chip(
      "chip",
      cl::desc("LQCloud qpu_name for lqcloud backend (e.g. MQ02, QZ02, QZ01, AGate)."));
static cl::opt<std::string> PulseCalib(
    "pulse-calib", cl::desc("Pulse calibration JSON for pulse-backend (qllvm-pulse-calib-v0)."),
    cl::value_desc("file.json"));
static cl::opt<std::string> PulseLayout(
    "pulse-layout",
    cl::desc("LQCloud logical pulse: comma-separated physical qubit ids per logical 0,1,..."),
    cl::value_desc("0,6,1,..."));
static cl::opt<bool> LogicalPulseSchedule(
    "logical-pulse-schedule",
    cl::desc("Emit lqcloud-schedule ops in logical qubit indices (use with -pulse-layout)."),
    cl::init(false));

static cl::opt<double> approximationBudget("approx-budget", cl::desc("Full diamond-distance budget for near-identity deletions"), cl::init(1e-6));
// Modified November 2026: expose reproducible SABRE search controls.
static cl::opt<std::string> sabreHeuristic("sabre-heuristic", cl::init("decay"));
static cl::opt<std::string> sabreReport("sabre-report", cl::init(""));
static cl::opt<std::string> sabreInitialLayout("sabre-initial-layout", cl::init(""));
static cl::opt<unsigned> sabreSeed("sabre-seed", cl::init(42));
static cl::opt<int> sabreLayoutTrials("sabre-layout-trials", cl::init(5));
static cl::opt<int> sabreSwapTrials("sabre-swap-trials", cl::init(5));
static cl::opt<int> sabreIterations("sabre-iterations", cl::init(3));
static cl::opt<bool> readoutSubgraph(
    "readout-subgraph",
    cl::desc("Restrict SABRE to a connected subgraph with the best readout fidelity. Requires -pulse-calib. Coupling defaults to coupler_metrics in that file."));
static cl::opt<bool> sabreMapBeforeOpt(
    "sabre-map-before-opt",
    cl::desc("Run SABRE layout and routing in MLIR before the optimization passes (used by the -sabre-cpp driver flow)."));
static cl::opt<bool> exactRotations("exact-rotations", cl::desc("Disable nonzero near-identity deletions"));
static cl::opt<std::string> approximationReport("approx-report", cl::desc("Write the near-identity deletion budget report as JSON"));

int main(int argc, char** argv) {
  llvm::sys::PrintStackTraceOnErrorSignal(argv[0]);
  mlir::registerAsmPrinterCLOptions();
  mlir::registerMLIRContextCLOptions();
  mlir::registerPassManagerCLOptions();

  cl::ParseCommandLineOptions(argc, argv, "qllvm quantum assembly compiler\n");

  if (mlir_debug_dialect_conversion) {
#ifndef NDEBUG
    // LLVM's debug helpers are macros/no-ops in optimized builds.
    llvm::DebugFlag = true;
    llvm::setCurrentDebugType("dialect-conversion");
#endif
  }

  qllvm::CompilationOptions opts;
  opts.traceTimings = TraceTimings;
  opts.inputFile = inputFilename.getValue();
  opts.addEntryPoint = !noEntryPoint;
  opts.kernelName = mlir_specified_func_name.getValue();
  opts.optLevel = OptLevelO1 ? 1 : 0;
  opts.qOptimizations = mlir_quantum_opt || OptLevelO1;
  opts.emitMLIR = EmitMLIR;
  opts.emitQIR = EmitQIR;
  opts.emitBackend = EmitBackend.getValue();
  if (EmitQASM) opts.emitBackend = "qasm-backend";
  opts.outputPath = OutputPath.getValue();
  if (opts.outputPath.empty()) opts.outputPath = OutputQASM.getValue();
  opts.outputLlPath = OutputLl.getValue();
  opts.circuitState = circuit_state;
  opts.passCount = pass_count;
  opts.passEffect = pass_effect;
  opts.synOpt = syn_opt;
  opts.randomSeq = random_seq;
  if (!input_backend.getValue().empty()) opts.extraArgs["input_backend"] = input_backend.getValue();
  if (!customPassSequence.empty()) opts.customPassSequenceFile = customPassSequence.getValue();
  if (!qpu.getValue().empty()) opts.extraArgs["qpu"] = qpu.getValue();
  
  if (!basicgate.getValue().empty()) {
    std::unordered_set<std::string> gates;
    std::string bg = basicgate.getValue();
    std::string content = bg.substr(1, bg.size() - 2);
    std::stringstream ss(content);
    std::string token;
    while (std::getline(ss, token, ',')) gates.insert(token);
    opts.basicGateSet = gates;
  }
  if (opts.extraArgs["qpu"] == "tianyan"){
    std::unordered_set<std::string> gates = {"rx","ry","rz","h","cz"};
    opts.basicGateSet = gates;
  }
  if (opts.extraArgs["qpu"] == "originquantum"){
    std::unordered_set<std::string> gates = {"rx","ry","rz","h","cz"};
    opts.basicGateSet = gates;
  }
  if (opts.extraArgs["qpu"] == "trappedion-qasm"){
    std::unordered_set<std::string> gates = {"rx","ry","rz","h","cx"};
    opts.basicGateSet = gates;
  }
  if (opts.extraArgs["qpu"] == "lqcloud" || opts.extraArgs["qpu"] == "lqcloud-sequence" ||
      opts.extraArgs["qpu"] == "lqcloud-submit"){
    std::unordered_set<std::string> gates = {"rx","ry","rz","h","cz","cx","y","x","z","s","sdg","t"};
    opts.basicGateSet = gates;
  }
  if (opts.emitBackend == "lqcloud-sequence" && opts.extraArgs["qpu"].empty()) {
    opts.extraArgs["qpu"] = "lqcloud-sequence";
  }
  if (opts.emitBackend == "lqcloud-submit" && opts.extraArgs["qpu"].empty()) {
    opts.extraArgs["qpu"] = "lqcloud-submit";
  }
  if (opts.extraArgs["qpu"] == "pulse-backend") {
    std::unordered_set<std::string> gates = {"rx", "ry", "rz", "h", "cz", "x", "y", "z", "cnot"};
    opts.basicGateSet = gates;
  }
  if (opts.emitBackend == "pulse-backend" && opts.extraArgs["qpu"].empty()) {
    opts.extraArgs["qpu"] = "pulse-backend";
  }

  const bool couplingFromCalib =
      sabre_coupling_map.getValue().empty() || sabre_coupling_map == "auto";
  const bool wantSabre =
      !sabre_coupling_map.getValue().empty() || readoutSubgraph;
  if (wantSabre) {
    qllvm::sabre::SabreOptions sabreOpts;
    qllvm::LqcloudCalib calib;
    // A supplied calibration also provides two-qubit error weights for
    // noise-aware placement, even when the coupling graph comes from an
    // explicit edge list or -qpu-config.
    const bool needCalib =
        couplingFromCalib || readoutSubgraph || !PulseCalib.getValue().empty();
    if (needCalib) {
      if (PulseCalib.getValue().empty()) {
        llvm::errs() << (readoutSubgraph ? "-readout-subgraph" : "-sabre-coupling-map=auto")
                     << " requires -pulse-calib\n";
        return 1;
      }
      if (!calib.loadFromFile(PulseCalib.getValue())) {
        llvm::errs() << "Failed to load calibration: " << PulseCalib.getValue()
                     << "\n";
        return 1;
      }
    }
    if (couplingFromCalib) {
      sabreOpts.couplingEdges = calib.couplingEdges();
      if (sabreOpts.couplingEdges.empty()) {
        llvm::errs() << "Calibration has no coupler_metrics edges: "
                     << PulseCalib.getValue() << "\n";
        return 1;
      }
      llvm::errs() << "[sabre] coupling edges=" << sabreOpts.couplingEdges.size()
                   << " from " << PulseCalib.getValue() << "\n";
    } else {
      std::string s = sabre_coupling_map.getValue();
      for (size_t i = 0; i < s.size(); ) {
        size_t sep = s.find(';', i);
        std::string pair = (sep == std::string::npos) ? s.substr(i) : s.substr(i, sep - i);
        size_t c = pair.find(',');
        if (c != std::string::npos) {
          int a = std::stoi(pair.substr(0, c));
          int b = std::stoi(pair.substr(c + 1));
          sabreOpts.couplingEdges.push_back({a, b});
        }
        i = (sep == std::string::npos) ? s.size() : sep + 1;
      }
    }
    if (sabreOpts.couplingEdges.empty()) {
      llvm::errs() << "SABRE coupling map is empty\n";
      return 1;
    }
    if ((sabreHeuristic != "basic" && sabreHeuristic != "lookahead" &&
         sabreHeuristic != "decay") || sabreLayoutTrials < 1 ||
         sabreSwapTrials < 1 || sabreIterations < 0) {
      llvm::errs() << "Invalid SABRE heuristic or trial/iteration count\n";
      return 1;
    }
    sabreOpts.reportPath = sabreReport;
    if (!sabreInitialLayout.empty()) {
      std::vector<int> initial;
      std::stringstream text(sabreInitialLayout.getValue());
      std::string item;
      try {
        while (std::getline(text, item, ',')) initial.push_back(std::stoi(item));
      } catch (...) { llvm::errs() << "Invalid SABRE initial layout\n"; return 1; }
      sabreOpts.initialLayout = initial;
    }
    sabreOpts.heuristic = sabreHeuristic;
    sabreOpts.layoutTrials = sabreLayoutTrials;
    sabreOpts.swapTrials = sabreSwapTrials;
    sabreOpts.maxIterations = sabreIterations;
    sabreOpts.seed = sabreSeed;
    sabreOpts.mapBeforeOptimization = sabreMapBeforeOpt;
    if (needCalib) {
      int maxId = 0;
      for (const auto& e : sabreOpts.couplingEdges)
        maxId = std::max(maxId, std::max(e.first, e.second));
      sabreOpts.noiseWidth = maxId + 1;
      std::vector<double> lengths;
      lengths.reserve(sabreOpts.couplingEdges.size());
      for (const auto& e : sabreOpts.couplingEdges) {
        auto len = calib.czLengthNs(e.first, e.second);
        lengths.push_back(len ? *len : 80.0);
      }
      sabreOpts.twoQubitError = qllvm::sabre::twoQubitErrorFromLengths(
          sabreOpts.noiseWidth, sabreOpts.couplingEdges, lengths);
    }
    if (readoutSubgraph) {
      int maxId = std::max(0, sabreOpts.noiseWidth - 1);
      std::vector<double> fidelity(static_cast<size_t>(maxId) + 1, -1.0);
      bool any = false;
      for (int q = 0; q <= maxId; ++q) {
        const qllvm::LqcloudQubitTiming* timing = calib.qubit(q);
        if (!timing) continue;
        double f = timing->assignmentFidelity();
        if (f < 0.0) continue;
        fidelity[static_cast<size_t>(q)] = f;
        any = true;
      }
      if (!any) {
        llvm::errs() << "Calibration has no measure_f0/measure_f1 readout fidelities\n";
        return 1;
      }
      sabreOpts.readoutFidelity = std::move(fidelity);
    }
    opts.sabreOptions = sabreOpts;
  }

  

  if (!qrt.getValue().empty()) opts.extraArgs["qrt"] = qrt.getValue();
  if (!shots.getValue().empty()) opts.extraArgs["shots"] = shots.getValue();
  if (!chip.getValue().empty()) opts.extraArgs["chip"] = chip.getValue();
  if (!PulseCalib.getValue().empty()) opts.extraArgs["pulse_calib"] = PulseCalib.getValue();
  if (!PulseLayout.getValue().empty()) opts.extraArgs["pulse_layout"] = PulseLayout.getValue();
  if (LogicalPulseSchedule.getValue())
    opts.extraArgs["logical_pulse_schedule"] = "1";
#ifndef ZHUYU
  if (!placement.getValue().empty()) opts.extraArgs["placement"] = placement.getValue();
#endif
  if (verbose_error) opts.extraArgs["verbose_error"] = "";
  if (print_final_submission) opts.extraArgs["print_final_submission"] = "";
  
  std::ostringstream budgetText;
  budgetText << std::setprecision(17) << (exactRotations ? 0.0 : approximationBudget.getValue());
  opts.extraArgs["_qllvm_near_budget"] = budgetText.str();
  qllvm::CompilationResult result;
  try {
    result = qllvm::runCompilationPipeline(opts);
  } catch (const std::exception &error) {
    std::cerr << "[qllvm-compile] " << error.what() << std::endl;
    return 1;
  }

  if (result.exitCode == 0 && !approximationReport.empty()) {
    std::ofstream report(approximationReport.getValue());
    if (!report) { std::cerr << "Cannot write approximation report" << std::endl; return 1; }
    const auto &budget = qllvm::approximation::current;
    report << std::setprecision(17)
           << "{\n  \"scope\": \"intentional near-identity deletions only\",\n"
           << "  \"full_diamond_convention\": true,\n"
           << "  \"limit\": " << budget.limit << ",\n"
           << "  \"charged_upper_bound\": " << budget.spent << ",\n"
           << "  \"accepted_deletions\": " << budget.deletions << ",\n"
           << "  \"retained_by_budget\": " << budget.retainedByBudget << ",\n"
           << "  \"other_pass_roundoff_included\": false\n}\n";
  }

  if (result.exitCode != 0 && !result.errorMessage.empty()) {
    std::cerr << "\033[1m\033[91m" << result.errorMessage << "\033[0m\n";
  }

  return result.exitCode;
}
