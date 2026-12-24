// SPDX-License-Identifier: GPLv3-or-later WITH Appstore-exception
// Copyright (C) 2026 Jason Buecker (Random Planet)
#include "SonobusHubLayout.h"
#include <juce_core/juce_core.h>
#include <juce_data_structures/juce_data_structures.h>

// A layout is kept and passed on to the other players only when every group's channel range fits the 64 channels a
// player can have: the players use these numbers to index their audio buffers.
bool hubLayoutIsSane(const char* blob, size_t size)
{
    if (!blob || size == 0 || size > 8192) return false;
    juce::ValueTree tree = juce::ValueTree::readFromData(blob, size);
    if (!tree.isValid() || tree.getNumChildren() > 64) return false;
    for (int i = 0; i < tree.getNumChildren(); ++i) {
        auto g = tree.getChild(i);
        const double start = (double) g.getProperty("chanstart", 0), count = (double) g.getProperty("numchan", 1);
        if (!(start >= 0.0 && start < 64.0 && count >= 0.0 && count <= 64.0 && start + count <= 64.0)) return false;
    }
    return true;
}

std::vector<std::string> hubParseChannelNames(const char* blob, size_t size)
{
    std::vector<std::string> out;
    if (!blob || size == 0) return out;
    juce::ValueTree tree = juce::ValueTree::readFromData(blob, size);
    if (!tree.isValid()) return out;
    for (int i = 0; i < tree.getNumChildren(); ++i) {
        auto g = tree.getChild(i);
        const juce::String name = g.getProperty("name").toString().trim();
        const int n = juce::jlimit(1, 64, (int) g.getProperty("numchan", 1));   // a player sends this: never trust the count
        for (int c = 0; c < n && out.size() <= 256; ++c) {
            juce::String label = name;
            if (n > 1) label = (name.isEmpty() ? juce::String("Ch") : name) + " " + juce::String(c + 1);
            if (label.isEmpty()) label = "Ch " + juce::String((int) out.size() + 1);
            out.push_back(label.toStdString());
        }
        if (out.size() > 256) break;
    }
    return out;
}
