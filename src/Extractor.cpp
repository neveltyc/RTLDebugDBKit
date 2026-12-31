// Copyright (c) 2026 neveltyc
// released under the BSD 3-Clause License (see LICENSE)

#include "Extractor.h"

#include "slang/analysis/AnalysisManager.h"
#include "slang/ast/Compilation.h"
#include "slang/text/SourceManager.h"

#include "DesignDb.h"
#include "extract/SourceLocator.h"
#include "extract/Stamper.h"
#include "extract/SymbolText.h"
#include "extract/TemplateBuilder.h"
#include "extract/TypeLayout.h"

namespace designdb {

// slang can share a body for a scalar and [0:0], or for structs whose
// fields have different typedef names. Both distinctions are visible in SQL.
static bool distinctTypes(const slang::ast::InstanceBodySymbol& body,
                          const slang::ast::InstanceBodySymbol& cached) {
    using namespace slang::ast;
    auto params = body.getParameters();
    auto other = cached.getParameters();
    for (size_t i = 0; i < params.size(); ++i) {
        auto* a = detail::layoutParameter(*params[i]);
        auto* b = detail::layoutParameter(*other[i]);
        if (a != b && (!a || !b || !detail::sameParameterLayout(*a, *b, body, cached)))
            return true;
    }
    return false;
}

bool prepareTypeSpecializations(slang::ast::Compilation& compilation) {
    using namespace slang::ast;
    const bool fullyElaborated = compilation.hasFlag(CompilationFlags::DisableInstanceCaching);
    bool ready = true;
    auto prepare = [&](auto& self, const InstanceSymbol& inst) -> void {
        if (!ready)
            return;
        if (auto* cached = inst.getCanonicalBody()) {
            if (!distinctTypes(inst.body, *cached) &&
                !(fullyElaborated && detail::hasSpecializedInterface(inst.body)))
                return;
            if (!fullyElaborated) {
                ready = false;
                return;
            }
            // DisableInstanceCaching visits every body but still records
            // canonical links that the analysis manager follows.
            inst.setCanonicalBody(nullptr);
        }
        detail::forEachInstance(inst.body, [&](const InstanceSymbol& child) {
            self(self, child);
        });
    };
    for (auto* inst : compilation.getRoot().topInstances)
        prepare(prepare, *inst);
    return ready;
}

Stats extract(slang::ast::Compilation& compilation,
              slang::analysis::AnalysisManager& analysis, Writer& writer) {
    Stats stats;
    detail::SourceLocator locator(*compilation.getSourceManager(), writer);

    // Pass 1: one template per (definition, parameter values) group -- the
    // analyzed body's nets, terminals, statements, references and
    // dependencies, held with template-local indices.
    detail::TemplateSet templates =
        detail::buildTemplates(compilation, analysis, writer, locator, stats);

    // Pass 2: replay each template once per elaborated occurrence, with fresh
    // ids. By reference: `templates` holds every row of every analyzed body,
    // which on a large design is most of what the process is holding.
    detail::stampDesign(compilation, writer, locator, stats, templates);

    // Last, and only now: a file row can be interned by anything above, so the
    // as-written spellings are complete only once both passes have run.
    writer.linkSourceFiles(locator.origins());
    return stats;
}

} // namespace designdb
