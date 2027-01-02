// Copyright (c) 2026 neveltyc
// released under the BSD 3-Clause License (see LICENSE)
//
// Source locations, interned.
//
// The one thing the two passes share. When the extractor was one class, exactly
// two of its 47 methods were reachable from both the template build and the
// stamping: these. Everything else belonged to one side or the other, which is
// what made splitting along that seam worth doing -- and why TemplateBuilder
// and Stamper each take a locator rather than owning one.
//
// A location is a file id plus a line and column, and the three travel
// together -- taking the line from a statement and the file from its enclosing
// procedure names a line in a file that does not contain it.

#pragma once

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "DesignDb.h"
#include "extract/SymbolText.h"
#include "extract/Template.h"

namespace designdb::detail {

class SourceLocator {
public:
    SourceLocator(const slang::SourceManager& sm, Writer& w) :
        sourceManager(sm), writer(w) {}

    /// Interns `loc`'s file, line and column as a template location. `fallback`
    /// is what an absent location becomes -- normally the enclosing
    /// procedure's, so a statement slang gave no position still lands
    /// somewhere true rather than nowhere.
    TplLoc locate(slang::SourceLocation loc, const TplLoc& fallback = {}) {
        return locate(slang::SourceRange(loc, {}), fallback);
    }

    /// Keep the navigation point even when the source cannot be sliced.
    TplLoc locate(slang::SourceRange range, const TplLoc& fallback = {}) {
        if (!range.start())
            return fallback;
        Where w = whereOf(range.start(), sourceManager);
        noteFile(range.start(), w.file);
        TplLoc result{writer.internFile(w.file), w.line, w.column};
        auto end = range.end();
        if (!end || !w.line || !w.column)
            return result;
        const auto start = sourceManager.getFullyExpandedLoc(range.start());
        // getFullyExpandedLoc maps both ends to the opening backtick.
        // Climb the same expansion chain using exclusive ends instead.
        while (sourceManager.isMacroLoc(end))
            end = sourceManager.getExpansionRange(end).end();
        if (start.buffer() != end.buffer() || end <= start ||
            sourceManager.getRawFileName(start.buffer()) != w.file ||
            sourceManager.getFileName(end) != w.file)
            return result;
        const auto line = sourceManager.getLineNumber(end);
        const auto col = sourceManager.getColumnNumber(end);
        const auto& starts = physicalLineStarts(start.buffer());
        if (w.line <= starts.size() && line && line <= starts.size() &&
            starts[w.line - 1] + w.column - 1 == start.offset() &&
            starts[line - 1] + col - 1 == end.offset()) {
            result.endLine = uint32_t(line);
            result.endCol = uint32_t(col);
        }
        return result;
    }

    /// Every as-written spelling mapped to the absolute path the buffer really
    /// came from, for Writer::linkSourceFiles once the rows are out.
    const std::unordered_map<std::string, std::string>& origins() const {
        return fileOrigins;
    }

private:
    // `line can remap numbers without changing the filename. slang's
    // public line numbers are logical; validate against physical bytes.
    const std::vector<size_t>& physicalLineStarts(slang::BufferID buffer) {
        auto& starts = lineStarts[buffer.getId()];
        if (starts.empty()) {
            starts.push_back(0);
            const auto text = sourceManager.getSourceText(buffer);
            for (size_t i = 0; i < text.size(); i++) {
                if (text[i] != '\n' && text[i] != '\r')
                    continue;
                if (i + 1 < text.size() && text[i] != text[i + 1] &&
                    (text[i + 1] == '\n' || text[i + 1] == '\r'))
                    i++;
                starts.push_back(i + 1);
            }
        }
        return starts;
    }

    void noteFile(slang::SourceLocation loc, const std::string& asWritten) {
        if (!loc || asWritten.empty())
            return;
        if (physicalFiles.contains(asWritten))
            return;
        auto buffer = sourceManager.getFullyExpandedLoc(loc).buffer();
        const auto& path = sourceManager.getFullPath(buffer);
        if (path.empty())
            return;
        // A logical filename in a `line directive can name a real input.
        if (sourceManager.getRawFileName(buffer) == asWritten) {
            fileOrigins[asWritten] = path.string();
            physicalFiles.insert(asWritten);
        }
        else
            fileOrigins.try_emplace(asWritten, path.string());
    }

    const slang::SourceManager& sourceManager;
    Writer& writer;
    std::unordered_map<uint32_t, std::vector<size_t>> lineStarts;
    std::unordered_set<std::string> physicalFiles;
    std::unordered_map<std::string, std::string> fileOrigins;
};

} // namespace designdb::detail
