// SPDX-License-Identifier: MIT
//
// dirwatch - cross-platform, event-driven directory watching for C++23.
//
//   dirwatch::Watcher w;
//   w.watch("/data/inbox");
//   w.on(dirwatch::Action::Created, {.include = {"*.csv"}},
//        [](const dirwatch::Event& e) { ingest(e.path); });
//
#pragma once

#include <dirwatch/error.hpp>
#include <dirwatch/event.hpp>
#include <dirwatch/glob.hpp>
#include <dirwatch/options.hpp>
#include <dirwatch/watcher.hpp>

#define DIRWATCH_VERSION_MAJOR 0
#define DIRWATCH_VERSION_MINOR 1
#define DIRWATCH_VERSION_PATCH 0
