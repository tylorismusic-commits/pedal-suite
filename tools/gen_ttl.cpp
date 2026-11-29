// Pedal Suite — LV2 metadata generator
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Emits lv2/pedal_suite.ttl, lv2/manifest.ttl and lv2/presets.ttl straight from
// src/params.hpp and src/presets.hpp. Because the generator is compiled
// against the same headers as the plugin, the metadata cannot drift from the
// code.
//
//   rack_ttl_gen                 write the files next to ./lv2
//   rack_ttl_gen --check         exit 1 if the committed files are stale
//   rack_ttl_gen --root <dir>    use <dir>/lv2 instead of ./lv2

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "params.hpp"
#include "presets.hpp"
#include "version.hpp"

namespace {

constexpr const char* kUri =
    "https://github.com/tylorismusic-commits/pedal-suite";
constexpr const char* kName = "Pedal Suite";
constexpr const char* kShortDesc =
    "Eight-slot virtual guitar and bass pedalboard with drive, pitch, "
    "modulation, delay, reverb and utility pedals";
constexpr const char* kDescription =
    "A two-page serial pedalboard in the Suite visual language. Each slot hosts "
    "a compact stompbox: boost, overdrive, fuzz, pitch, modulation, delay, "
    "reverb, dynamics or utility.";
constexpr const char* kLicense = "https://spdx.org/licenses/GPL-3.0-or-later.html";
constexpr const char* kMaintainer = "tylorismusic";
constexpr const char* kHomepage =
    "https://github.com/tylorismusic-commits/pedal-suite";
constexpr const char* kPluginBinary = "pedal_suite.so";
constexpr const char* kUiBinary = "pedal_suite_ui.so";

struct MeterPort {
  const char* symbol;
  const char* name;
  bool latency = false;
  bool gr = false;
};

constexpr MeterPort kMeters[] = {
    {"in_peak_l", "Input Peak Left"},
    {"in_peak_r", "Input Peak Right"},
    {"out_peak_l", "Output Peak Left"},
    {"out_peak_r", "Output Peak Right"},
    {"in_peak", "Input Peak"},
    {"out_peak", "Output Peak"},
    {"slot1_gr", "Slot 1 Gain Reduction", false, true},
    {"slot2_gr", "Slot 2 Gain Reduction", false, true},
    {"slot3_gr", "Slot 3 Gain Reduction", false, true},
    {"slot4_gr", "Slot 4 Gain Reduction", false, true},
    {"slot5_gr", "Slot 5 Gain Reduction", false, true},
    {"slot6_gr", "Slot 6 Gain Reduction", false, true},
    {"slot7_gr", "Slot 7 Gain Reduction", false, true},
    {"slot8_gr", "Slot 8 Gain Reduction", false, true},
    {"latency", "Latency", true},
};

constexpr int kAudioPorts = 4;

std::string groupSlug(const char* module) {
  std::string out;
  for (const char* p = module; *p; ++p) {
    if (*p != ' ' && *p != '\t') {
      out += static_cast<char>(std::tolower(static_cast<unsigned char>(*p)));
    }
  }
  return out;
}

std::string groupUri(const char* module) {
  return std::string(kUri) + "#" + groupSlug(module);
}

std::string num(double v) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.6g", v);
  return buf;
}

std::string escaped(const std::string& s) {
  std::string out;
  for (char c : s) {
    if (c == '"' || c == '\\') {
      out += '\\';
    }
    out += c;
  }
  return out;
}

std::string slug(const std::string& s) {
  std::string out;
  for (char c : s) {
    if (std::isalnum(static_cast<unsigned char>(c))) {
      out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    } else if (!out.empty() && out.back() != '-') {
      out += '-';
    }
  }
  while (!out.empty() && out.back() == '-') {
    out.pop_back();
  }
  return out.empty() ? "group" : out;
}

std::string portBlock(int index, const char* symbol, const char* name,
                      double minimum, double maximum, double def, bool integer,
                      bool toggled, const pedal::Labels& labels, const char* unit,
                      const char* group, bool output, bool notOnGui = true,
                      bool hidden = false) {
  std::ostringstream out;
  out << "    [\n";
  out << "        a lv2:" << (output ? "OutputPort" : "InputPort")
      << " , lv2:ControlPort ;\n";
  out << "        lv2:index " << index << " ;\n";
  out << "        lv2:symbol \"" << symbol << "\" ;\n";
  out << "        lv2:name \"" << name << "\" ;\n";
  out << "        lv2:default " << num(def) << " ;\n";
  out << "        lv2:minimum " << num(minimum) << " ;\n";
  out << "        lv2:maximum " << num(maximum) << " ;\n";
  if (integer) {
    out << "        lv2:portProperty lv2:integer ;\n";
  }
  if (toggled) {
    out << "        lv2:portProperty lv2:toggled ;\n";
  }
  if (labels.count > 0) {
    out << "        lv2:scalePoint ";
    for (int i = 0; i < labels.count; ++i) {
      if (i > 0) {
        out << " ,\n            ";
      }
      out << "[ rdf:value " << i << " ; rdfs:label \""
          << escaped(labels.names[i]) << "\" ]";
    }
    out << " ;\n";
  }
  const char* unitUri = nullptr;
  if (unit) {
    if (std::strcmp(unit, "dB") == 0) unitUri = "db";
    else if (std::strcmp(unit, "Hz") == 0) unitUri = "hz";
    else if (std::strcmp(unit, "%") == 0) unitUri = "pc";
    else if (std::strcmp(unit, "ms") == 0) unitUri = "ms";
    else if (std::strcmp(unit, "st") == 0) unitUri = "semitone12TET";
  }
  if (unitUri) {
    out << "        units:unit units:" << unitUri << " ;\n";
  }
  if ((output && notOnGui) || hidden) {
    out << "        lv2:portProperty pprops:notOnGUI ;\n";
  }
  out << "        pg:group <" << group << "> ;\n";
  out << "    ]";
  return out.str();
}

std::string buildPluginTtl() {
  std::ostringstream out;
  out << "# Generated by tools/gen_ttl.cpp - do not edit.\n";
  out << "@prefix lv2:  <http://lv2plug.in/ns/lv2core#> .\n";
  out << "@prefix rdfs: <http://www.w3.org/2000/01/rdf-schema#> .\n";
  out << "@prefix doap: <http://usefulinc.com/ns/doap#> .\n";
  out << "@prefix units: <http://lv2plug.in/ns/extensions/units#> .\n";
  out << "@prefix ui:   <http://lv2plug.in/ns/extensions/ui#> .\n";
  out << "@prefix pg:   <http://lv2plug.in/ns/ext/port-groups#> .\n";
  out << "@prefix foaf: <http://xmlns.com/foaf/0.1/> .\n";
  out << "@prefix pprops: <http://lv2plug.in/ns/ext/port-props#> .\n";
  out << "@prefix atom:  <http://lv2plug.in/ns/ext/atom#> .\n";
  out << "@prefix midi:  <http://lv2plug.in/ns/ext/midi#> .\n";
  out << "@prefix urid:  <http://lv2plug.in/ns/ext/urid#> .\n";
  out << "@prefix rdf:  <http://www.w3.org/1999/02/22-rdf-syntax-ns#> .\n";
  out << "\n";
  out << "<" << kUri << ">\n";
  out << "    a lv2:Plugin , doap:Project ;\n";
  out << "    doap:name \"" << kName << "\" ;\n";
  out << "    doap:shortdesc \"" << kShortDesc << "\" ;\n";
  out << "    doap:description \"" << kDescription << "\"@en ;\n";
  out << "    doap:license <" << kLicense << "> ;\n";
  out << "    doap:maintainer [\n";
  out << "        foaf:name \"" << kMaintainer << "\" ;\n";
  out << "        foaf:homepage <" << kHomepage << "> ;\n";
  out << "    ] ;\n";
  out << "    doap:homepage <" << kHomepage << "> ;\n";
  out << "    lv2:minorVersion " << pedal::kVersionMinor << " ;\n";
  out << "    lv2:microVersion " << pedal::kVersionMicro << " ;\n";
  out << "    lv2:binary <" << kPluginBinary << "> ;\n";
  out << "    rdfs:seeAlso <manifest.ttl> ;\n";
  out << "    ui:ui <" << kUri << "#ui> ;\n";
  out << "    lv2:optionalFeature lv2:hardRTCapable ;\n";
  out << "    lv2:requiredFeature urid:map ;\n";
  out << "    lv2:port\n";

  std::vector<std::string> ports;
  const char* const audio[4][3] = {
      {"in_l", "Input Left", "in"},
      {"in_r", "Input Right", "in"},
      {"out_l", "Output Left", "out"},
      {"out_r", "Output Right", "out"},
  };
  for (int i = 0; i < kAudioPorts; ++i) {
    std::ostringstream p;
    p << "    [\n";
    p << "        a lv2:AudioPort , lv2:"
      << (std::strcmp(audio[i][2], "in") == 0 ? "InputPort" : "OutputPort")
      << " ;\n";
    p << "        lv2:index " << i << " ;\n";
    p << "        lv2:symbol \"" << audio[i][0] << "\" ;\n";
    p << "        lv2:name \"" << audio[i][1] << "\" ;\n";
    p << "    ]";
    ports.push_back(p.str());
  }

  for (uint32_t id = 0; id < pedal::P_COUNT; ++id) {
    const pedal::ParamSpec& s = pedal::kParamSpecs[id];
    ports.push_back(portBlock(static_cast<int>(kAudioPorts + id), s.symbol,
                              s.name, s.min, s.max, s.def, s.stepped, s.toggled,
                              s.labels, s.unit, groupUri(s.module).c_str(),
                              false, true, s.hidden));
  }

  int index = kAudioPorts + static_cast<int>(pedal::P_COUNT);
  for (const MeterPort& m : kMeters) {
    if (m.latency) {
      std::ostringstream p;
      p << "    [\n";
      p << "        a lv2:OutputPort , lv2:ControlPort ;\n";
      p << "        lv2:index " << index++ << " ;\n";
      p << "        lv2:symbol \"" << m.symbol << "\" ;\n";
      p << "        lv2:name \"" << m.name << "\" ;\n";
      p << "        lv2:default 0 ;\n";
      p << "        lv2:minimum 0 ;\n";
      p << "        lv2:maximum 100000 ;\n";
      p << "        lv2:designation lv2:latency ;\n";
      p << "        lv2:portProperty pprops:notOnGUI ;\n";
      p << "        pg:group <" << groupUri("Latency") << "> ;\n";
      p << "    ]";
      ports.push_back(p.str());
    } else {
      ports.push_back(portBlock(index++, m.symbol, m.name, -120.0, 24.0, 0.0,
                                false, false, {}, "dB",
                                groupUri("Meter").c_str(), true, !m.gr));
    }
  }

  {
    std::ostringstream p;
    p << "    [\n";
    p << "        a lv2:InputPort , atom:AtomPort ;\n";
    p << "        lv2:index " << index++ << " ;\n";
    p << "        lv2:symbol \"midi_in\" ;\n";
    p << "        lv2:name \"MIDI In\" ;\n";
    p << "        atom:bufferType atom:Sequence ;\n";
    p << "        atom:supports midi:MidiEvent ;\n";
    p << "    ]";
    ports.push_back(p.str());
  }

  {
    const char* const symbols[2] = {"midi_learn_slot", "midi_learn_expr"};
    const char* const names[2] = {"MIDI Learn Slot", "MIDI Learn Expression"};
    for (int i = 0; i < 2; ++i) {
      std::ostringstream p;
      p << "    [\n";
      p << "        a lv2:InputPort , lv2:ControlPort ;\n";
      p << "        lv2:index " << index++ << " ;\n";
      p << "        lv2:symbol \"" << symbols[i] << "\" ;\n";
      p << "        lv2:name \"" << names[i] << "\" ;\n";
      p << "        lv2:default " << (i == 0 ? -1 : 0) << " ;\n";
      p << "        lv2:minimum " << (i == 0 ? -1 : 0) << " ;\n";
      p << "        lv2:maximum " << (i == 0 ? 7 : 1) << " ;\n";
      if (i == 1) p << "        lv2:portProperty lv2:toggled ;\n";
      p << "        lv2:portProperty pprops:notOnGUI ;\n";
      p << "        pg:group <" << groupUri("MIDI") << "> ;\n";
      p << "    ]";
      ports.push_back(p.str());
    }
    const char* const stateSymbols[2] = {"midi_learn_slot_state",
                                         "midi_learn_expr_state"};
    const char* const stateNames[2] = {"MIDI Learn Slot State",
                                       "MIDI Learn Expression State"};
    for (int i = 0; i < 2; ++i) {
      std::ostringstream p;
      p << "    [\n";
      p << "        a lv2:OutputPort , lv2:ControlPort ;\n";
      p << "        lv2:index " << index++ << " ;\n";
      p << "        lv2:symbol \"" << stateSymbols[i] << "\" ;\n";
      p << "        lv2:name \"" << stateNames[i] << "\" ;\n";
      p << "        lv2:default " << (i == 0 ? -1 : 0) << " ;\n";
      p << "        lv2:minimum " << (i == 0 ? -1 : 0) << " ;\n";
      p << "        lv2:maximum " << (i == 0 ? 7 : 1) << " ;\n";
      p << "        lv2:portProperty pprops:notOnGUI ;\n";
      p << "        pg:group <" << groupUri("MIDI") << "> ;\n";
      p << "    ]";
      ports.push_back(p.str());
    }
  }

  {
    const char* const symbols[6] = {
        "midi_setlist_next", "midi_setlist_prev", "midi_setlist_pc_seq",
        "midi_setlist_pc_value", "midi_bank_next", "midi_bank_prev"};
    const char* const names[6] = {
        "MIDI Setlist Next", "MIDI Setlist Previous", "MIDI Setlist PC Seq",
        "MIDI Setlist PC Value", "MIDI Bank Next", "MIDI Bank Previous"};
    for (int i = 0; i < 6; ++i) {
      std::ostringstream p;
      p << "    [\n";
      p << "        a lv2:OutputPort , lv2:ControlPort ;\n";
      p << "        lv2:index " << index++ << " ;\n";
      p << "        lv2:symbol \"" << symbols[i] << "\" ;\n";
      p << "        lv2:name \"" << names[i] << "\" ;\n";
      p << "        lv2:default 0 ;\n";
      p << "        lv2:minimum " << (i == 3 ? -1 : 0) << " ;\n";
      p << "        lv2:maximum " << (i == 3 ? 127 : 1000000) << " ;\n";
      p << "        lv2:portProperty pprops:notOnGUI ;\n";
      p << "        pg:group <" << groupUri("MIDI") << "> ;\n";
      p << "    ]";
      ports.push_back(p.str());
    }
  }

  {
    const char* const inputs[4] = {"editor_open", "perf_bank_in",
                                   "perf_setlist_in", "perf_entry_in"};
    const char* const inputNames[4] = {
        "Editor Open", "Performance Bank", "Performance Setlist",
        "Performance Entry"};
    for (int i = 0; i < 4; ++i) {
      std::ostringstream p;
      p << "    [\n";
      p << "        a lv2:InputPort , lv2:ControlPort ;\n";
      p << "        lv2:index " << index++ << " ;\n";
      p << "        lv2:symbol \"" << inputs[i] << "\" ;\n";
      p << "        lv2:name \"" << inputNames[i] << "\" ;\n";
      p << "        lv2:default " << (i == 0 ? 0 : (i == 3 ? -1 : 0)) << " ;\n";
      p << "        lv2:minimum " << (i == 0 ? 0 : (i == 3 ? -1 : 0)) << " ;\n";
      p << "        lv2:maximum " << (i == 0 ? 1 : 1000) << " ;\n";
      p << "        lv2:portProperty pprops:notOnGUI ;\n";
      p << "        pg:group <" << groupUri("Performance") << "> ;\n";
      p << "    ]";
      ports.push_back(p.str());
    }
    const char* const outputs[4] = {"perf_bank", "perf_setlist", "perf_entry",
                                    "perf_revision"};
    const char* const outputNames[4] = {
        "Performance Bank", "Performance Setlist", "Performance Entry",
        "Performance Revision"};
    for (int i = 0; i < 4; ++i) {
      std::ostringstream p;
      p << "    [\n";
      p << "        a lv2:OutputPort , lv2:ControlPort ;\n";
      p << "        lv2:index " << index++ << " ;\n";
      p << "        lv2:symbol \"" << outputs[i] << "\" ;\n";
      p << "        lv2:name \"" << outputNames[i] << "\" ;\n";
      p << "        lv2:default " << (i == 2 ? -1 : 0) << " ;\n";
      p << "        lv2:minimum " << (i == 2 ? -1 : 0) << " ;\n";
      p << "        lv2:maximum " << (i == 3 ? 1000000 : 1000) << " ;\n";
      p << "        lv2:portProperty pprops:notOnGUI ;\n";
      p << "        pg:group <" << groupUri("Performance") << "> ;\n";
      p << "    ]";
      ports.push_back(p.str());
    }
  }

  for (size_t i = 0; i < ports.size(); ++i) {
    out << ports[i];
    out << (i + 1 == ports.size() ? " .\n" : " ,\n");
  }

  std::vector<std::string> seen;
  std::ostringstream groups;
  auto addGroup = [&](const char* module) {
    const std::string s = groupSlug(module);
    if (std::find(seen.begin(), seen.end(), s) != seen.end()) {
      return;
    }
    seen.push_back(s);
    groups << "\n<" << kUri << "#" << s << "> a pg:Group ; lv2:symbol \""
           << s << "\" ; lv2:name \"" << module << "\" .\n";
  };
  for (uint32_t id = 0; id < pedal::P_COUNT; ++id) {
    addGroup(pedal::kParamSpecs[id].module);
  }
  addGroup("Meter");
  addGroup("MIDI");
  addGroup("Performance");
  addGroup("Latency");
  out << "\n" << groups.str();
  return out.str();
}

std::string buildManifestTtl() {
  std::ostringstream out;
  out << "# Generated by tools/gen_ttl.cpp - do not edit.\n";
  out << "@prefix lv2:  <http://lv2plug.in/ns/lv2core#> .\n";
  out << "@prefix rdfs: <http://www.w3.org/2000/01/rdf-schema#> .\n";
  out << "@prefix ui:   <http://lv2plug.in/ns/extensions/ui#> .\n";
  out << "@prefix doap: <http://usefulinc.com/ns/doap#> .\n";
  out << "\n";
  out << "<" << kUri << ">\n";
  out << "    a lv2:Plugin , doap:Project ;\n";
  out << "    lv2:binary <" << kPluginBinary << "> ;\n";
  out << "    rdfs:seeAlso <pedal_suite.ttl> , <presets.ttl> ;\n";
  out << "    ui:ui <" << kUri << "#ui> .\n";
  out << "\n";
  out << "<" << kUri << "#ui>\n";
  out << "    a ui:X11UI ;\n";
  out << "    ui:binary <" << kUiBinary << "> ;\n";
  out << "    rdfs:label \"" << kName << " UI\" ;\n";
  out << "    lv2:requiredFeature ui:parent ;\n";
  out << "    lv2:optionalFeature ui:idleInterface ;\n";
  out << "    lv2:extensionData ui:idleInterface ;\n";
  out << "    rdfs:seeAlso <pedal_suite.ttl> .\n";
  return out.str();
}

std::string buildPresetsTtl() {
  struct Bank {
    std::string label;
    std::string uri;
  };
  std::vector<Bank> banks;
  std::vector<std::string> presetBlocks;
  std::set<std::string> used;

  for (int i = 0; i < pedal::kPresetCount; ++i) {
    const pedal::Preset& p = pedal::kPresets[i];
    const std::string bankSlug = slug(p.category == nullptr ? "" : p.category);
    auto it = std::find_if(banks.begin(), banks.end(), [&](const Bank& b) {
      return b.uri == std::string(kUri) + "#bank_" + bankSlug;
    });
    if (it == banks.end()) {
      banks.push_back(
          {p.category == nullptr ? "" : p.category,
           std::string(kUri) + "#bank_" + bankSlug});
    }

    std::string prefix = slug(p.name == nullptr ? "" : p.name);
    std::string presetSlug = prefix;
    int n = 2;
    while (!used.insert(presetSlug).second) {
      presetSlug = prefix + "-" + std::to_string(n++);
    }

    std::ostringstream out;
    out << "<" << kUri << "#preset_" << presetSlug << ">\n";
    out << "    a pset:Preset ;\n";
    out << "    lv2:appliesTo <" << kUri << "> ;\n";
    out << "    rdfs:label \"" << escaped(p.name == nullptr ? "" : p.name)
        << "\" ;\n";
    out << "    rdfs:comment \"" << escaped(p.category == nullptr ? "" : p.category)
        << "\" ;\n";
    out << "    pset:bank <" << kUri << "#bank_" << bankSlug << "> ;\n";

    std::vector<std::pair<const char*, double>> values;
    for (int j = 0; j < p.count; ++j) {
      const pedal::PresetValue& v = p.values[j];
      if (v.param < 0 || v.param >= static_cast<int>(pedal::P_COUNT)) {
        continue;
      }
      values.emplace_back(pedal::kParamSpecs[v.param].symbol,
                          static_cast<double>(v.value));
    }

    out << "    lv2:port\n";
    for (size_t v = 0; v < values.size(); ++v) {
      out << "    [ lv2:symbol \"" << values[v].first << "\" ; pset:value "
          << num(values[v].second) << " ]"
          << (v + 1 == values.size() ? " .\n" : " ,\n");
    }
    presetBlocks.push_back(out.str());
  }

  std::ostringstream out;
  out << "# Generated by tools/gen_ttl.cpp - do not edit.\n";
  out << "@prefix lv2:  <http://lv2plug.in/ns/lv2core#> .\n";
  out << "@prefix pset: <http://lv2plug.in/ns/ext/presets#> .\n";
  out << "@prefix rdfs: <http://www.w3.org/2000/01/rdf-schema#> .\n";
  out << "\n";
  for (const Bank& b : banks) {
    out << "<" << b.uri << ">\n";
    out << "    a pset:Bank ;\n";
    out << "    rdfs:label \"" << escaped(b.label) << "\" .\n";
    out << "\n";
  }
  for (const std::string& block : presetBlocks) {
    out << block << "\n";
  }
  return out.str();
}

bool checkOrWrite(const std::string& path, const std::string& content,
                  bool check) {
  if (check) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
      std::fprintf(stderr, "gen_ttl: missing %s\n", path.c_str());
      return false;
    }
    std::ostringstream existing;
    existing << in.rdbuf();
    // A Windows checkout may have CRLF in the working tree; the generated
    // metadata is LF regardless, and the comparison is about content.
    std::string have = existing.str();
    have.erase(std::remove(have.begin(), have.end(), '\r'), have.end());
    if (have != content) {
      std::fprintf(stderr,
                   "gen_ttl: %s is out of date - rebuild it with "
                   "`rack_ttl_gen`\n",
                   path.c_str());
      return false;
    }
    return true;
  }
  std::ofstream outFile(path, std::ios::binary | std::ios::trunc);
  if (!outFile) {
    std::fprintf(stderr, "gen_ttl: cannot write %s\n", path.c_str());
    return false;
  }
  outFile << content;
  return true;
}

} // namespace

int main(int argc, char** argv) {
  bool check = false;
  std::string root = ".";
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--check") == 0) {
      check = true;
    } else if (std::strcmp(argv[i], "--root") == 0 && i + 1 < argc) {
      root = argv[++i];
    } else if (std::strcmp(argv[i], "--help") == 0) {
      std::printf(
          "usage: rack_ttl_gen [--check] [--root <dir>]\n"
          "  writes <dir>/lv2/{pedal_suite,manifest,presets}.ttl\n");
      return 0;
    } else {
      std::fprintf(stderr, "gen_ttl: unknown argument %s\n", argv[i]);
      return 2;
    }
  }

  const std::string dir = root + "/lv2/";
  bool ok = true;
  ok &= checkOrWrite(dir + "pedal_suite.ttl", buildPluginTtl(), check);
  ok &= checkOrWrite(dir + "manifest.ttl", buildManifestTtl(), check);
  ok &= checkOrWrite(dir + "presets.ttl", buildPresetsTtl(), check);
  if (!ok) {
    return 1;
  }
  return 0;
}
