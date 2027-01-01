#pragma once
#include "orca.h"
#include <cstdint>

namespace orca {

// Snapshot of the user's current Orca desktop appearance.
struct Appearance {
  std::wstring theme = L"system";  // system | light | dark
  std::wstring fontFamily;         // appFontFamily (empty => Orca default)
  double zoomLevel = 0.0;          // Electron uiZoomLevel (zoomFactor = 1.2^level)
  bool dark = true;                // resolved effective theme
  bool valid = false;              // at least one source was read
  std::wstring source;             // diagnostics: "file", "db", "file+db", "default"
};

// Reads ~/.orca/settings.json first, falls back to the active profile's
// profile-state.db (read-only SQLite, WAL aware). Never throws; returns
// defaults (Orca's system theme) when nothing could be read.
bool readOrcaAppearance(Appearance& out);

// Cheap change-detection stamp over the files that can affect appearance.
uint64_t appearanceStamp();

} // namespace orca
