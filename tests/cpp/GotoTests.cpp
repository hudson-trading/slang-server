// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT

#include "utils/ServerHarness.h"
#include <catch2/generators/catch_generators.hpp>

#include "slang/util/OS.h"
#include "slang/util/ScopeGuard.h"

using namespace slang;

TEST_CASE("Array members retain their types with unknown shallow bounds", "[scan-gaps]") {
    for (auto parameter : {"parameter int COUNT, parameter int WIDTH = 3",
                           "parameter int COUNT = 2, parameter int WIDTH = 3",
                           "parameter int COUNT, parameter int WIDTH",
                           "parameter int COUNT = 2, parameter int WIDTH"}) {
        CAPTURE(parameter);
        ServerHarness server;
        auto doc = server.openFile("array_members.sv", fmt::format(R"(
module sample #({});
    typedef struct packed {{ logic [WIDTH-1:0] payload; int field; }} item_t;
    item_t unpacked_items[COUNT];
    item_t [COUNT-1:0] packed_items;
    item_t nested_items[COUNT][COUNT];
    typedef struct packed {{ item_t [COUNT-1:0] items; }} holder_t;
    holder_t holder;
    int index_value, result;
    always_comb begin
        result = unpacked_items[index_value].field;
        result = packed_items[index_value].field;
        result = nested_items[index_value][0].field;
        result = holder.items[index_value].field;
    end
endmodule
)",
                                                                   parameter));
        for (auto expression : {"unpacked_items[index_value].", "packed_items[index_value].",
                                "nested_items[index_value][0].", "holder.items[index_value]."}) {
            CAPTURE(expression);
            auto cursor = doc.after(std::string("result = ") + expression);
            auto definitions = cursor.getDefinitions();
            REQUIRE(definitions.size() == 1);
            CHECK(definitions.front().targetSelectionRange.start ==
                  doc.before("field;").getPosition());
            auto hover = doc.getHoverAt(cursor.m_offset);
            REQUIRE(hover);
            CHECK(rfl::get<lsp::MarkupContent>(hover->contents).value.find("field") !=
                  std::string::npos);
            auto items = cursor.getCompletions();
            CHECK(std::ranges::any_of(items, [](const CompletionHandle& item) {
                return item.m_item.label == "field";
            }));
        }
    }
}

TEST_CASE("Class methods resolve before their declarations in nested statements", "[scan-gaps]") {
    ServerHarness server;
    auto doc = server.openFile("forward_methods.sv", R"(
class Worker #(parameter int WIDTH = 4);
    function void run();
        if (WIDTH) begin
            int value = later();
        end
        void'(later());
    endfunction
    function int later(); return WIDTH; endfunction
endclass
)");
    for (auto cursor : {doc.after("value = "), doc.after("void'(")}) {
        auto definitions = cursor.getDefinitions();
        REQUIRE(definitions.size() == 1);
        CHECK(definitions.front().targetSelectionRange.start ==
              doc.after("function int ").getPosition());
        auto hover = doc.getHoverAt(cursor.m_offset);
        REQUIRE(hover);
        CHECK(rfl::get<lsp::MarkupContent>(hover->contents).value.find("later") !=
              std::string::npos);
    }
}

TEST_CASE("Calls resolve receivers declared after the enclosing class", "[scan-gaps]") {
    ServerHarness server;
    auto doc = server.openFile("forward_receiver.sv", R"(
module top;
    class Worker;
        function void run();
            controller.worker.consume(1);
        endfunction
        function void consume(int count); endfunction
    endclass
    class Controller;
        Worker worker;
    endclass
    Controller controller;
endmodule
)");
    for (const auto& diagnostic : doc.getDiagnostics()) {
        CAPTURE(diagnostic.message);
        CHECK(diagnostic.severity != lsp::DiagnosticSeverity::Error);
    }
    for (auto [reference, declaration, name] :
         {std::tuple{"controller.worker.consume", "Controller ", "controller"},
          std::tuple{"worker.consume", "Worker ", "worker"},
          std::tuple{"consume(1)", "function void ", "consume"}}) {
        CAPTURE(name);
        auto cursor = doc.before(reference);
        auto definitions = cursor.getDefinitions();
        REQUIRE(definitions.size() == 1);
        CHECK(definitions.front().targetSelectionRange.start ==
              doc.before(std::string(declaration) + name).after(declaration).getPosition());
        auto hover = doc.getHoverAt(cursor.m_offset);
        REQUIRE(hover);
        CHECK(rfl::get<lsp::MarkupContent>(hover->contents).value.find(name) != std::string::npos);
        auto items = cursor.getCompletions();
        CHECK(std::ranges::any_of(items, [&](const CompletionHandle& item) {
            return item.m_item.label == name;
        }));
    }
}

TEST_CASE("Forward receiver lookup respects compilation flags and local shadowing", "[scan-gaps]") {
    auto allowForward = GENERATE(false, true);
    auto shadowed = GENERATE(false, true);
    CAPTURE(allowForward, shadowed);
    ServerHarness server;
    if (allowForward) {
        Config config;
        config.flagsByFile.value().push_back({"test", "--allow-use-before-declare"});
        REQUIRE(server.loadConfig(config));
    }
    auto doc = server.openFile("forward_value.sv",
                               fmt::format(R"(
module top;
    class Worker;
        int value;
        function int read({});
            return controller.value;
        endfunction
    endclass
    Worker controller;
endmodule
)",
                                           shadowed ? "Worker controller" : ""));
    auto cursor = doc.after("return ");
    auto definitions = cursor.getDefinitions();
    if (!allowForward && !shadowed) {
        CHECK(definitions.empty());
        auto diagnostics = doc.getDiagnostics();
        CHECK(std::ranges::any_of(diagnostics, [](const auto& diagnostic) {
            return diagnostic.message.find("used before its declaration") != std::string::npos;
        }));
        return;
    }
    REQUIRE(definitions.size() == 1);
    CHECK(definitions.front().targetSelectionRange.start ==
          doc.before(shadowed ? "controller);" : "controller;").getPosition());
    auto member = doc.after("return controller.");
    auto memberDefinitions = member.getDefinitions();
    REQUIRE(memberDefinitions.size() == 1);
    CHECK(memberDefinitions.front().targetSelectionRange.start ==
          doc.before("value;").getPosition());
    REQUIRE(doc.getHoverAt(cursor.m_offset));
    REQUIRE(doc.getHoverAt(member.m_offset));
    auto items = member.getCompletions(".");
    CHECK(std::ranges::any_of(items, [](const CompletionHandle& item) {
        return item.m_item.label == "value";
    }));
}

TEST_CASE("Uninstantiated generic classes retain local feature scopes", "[generic-class]") {
    for (const auto& parameters :
         {"parameter int WIDTH = 4", "parameter int WIDTH", "parameter type T"}) {
        CAPTURE(parameters);
        ServerHarness server;
        auto doc = server.openFile("generic.sv", fmt::format(R"(
package sample_pkg;
    class Generic #({});
        int value;
        function int read(int arg);
            return value + arg;
        endfunction
    endclass
endpackage
)",
                                                             parameters));
        for (const auto& name : {"value", "arg"}) {
            CAPTURE(name);
            auto cursor = doc.after("return ").before(name);
            auto definitions = cursor.getDefinitions();
            REQUIRE(definitions.size() == 1);
            CHECK(definitions.front().targetUri == doc.m_uri);
            CHECK(definitions.front().targetSelectionRange.start == doc.before(name).getPosition());
            auto hover = doc.getHoverAt(cursor.m_offset);
            REQUIRE(hover);
            CHECK(rfl::get<lsp::MarkupContent>(hover->contents).value.find(name) !=
                  std::string::npos);
            auto items = cursor.getCompletions();
            auto item = std::ranges::find_if(items, [&](const CompletionHandle& item) {
                return item.m_item.label == name;
            });
            REQUIRE(item != items.end());
            item->resolve();
            REQUIRE(item->m_item.documentation);
            CHECK(rfl::get<lsp::MarkupContent>(*item->m_item.documentation).value.find(name) !=
                  std::string::npos);
        }
    }
}

TEST_CASE("Generic class scope compatibility supports navigation and completion",
          "[generic-class]") {
    auto allowScope = GENERATE(false, true);
    ServerHarness server;
    if (allowScope) {
        Config config;
        config.flagsByFile.value().push_back({"test", "--allow-generic-class-scope"});
        REQUIRE(server.loadConfig(config));
    }
    auto doc = server.openFile("generic_scope.sv", R"(
package sample_pkg;
    class Factory #(type T = int);
        static function T create();
            T value;
            return value;
        endfunction
    endclass
    class Generic #(int WIDTH = 8);
        typedef Factory#(bit [WIDTH-1:0]) type_id;
        localparam int LIMIT = WIDTH;
    endclass
endpackage
module top;
    localparam int RESULT = sample_pkg::Generic::LIMIT;
    logic [7:0] value = sample_pkg::Generic::type_id::create();
endmodule
)");
    auto diagnostics = doc.getDiagnostics();
    if (!allowScope) {
        CHECK(std::ranges::any_of(diagnostics, [](const auto& diagnostic) {
            return diagnostic.message.find("cannot refer to generic class") != std::string::npos;
        }));
        return;
    }
    CHECK(std::ranges::none_of(diagnostics, [](const auto& diagnostic) {
        return diagnostic.severity == lsp::DiagnosticSeverity::Error;
    }));
    for (auto name : {"LIMIT", "type_id", "create"}) {
        CAPTURE(name);
        auto cursor = doc.after("module top;").before(name);
        auto definitions = cursor.getDefinitions();
        REQUIRE(definitions.size() == 1);
        CHECK(definitions.front().targetSelectionRange.start == doc.before(name).getPosition());
        auto hover = doc.getHoverAt(cursor.m_offset);
        REQUIRE(hover);
        CHECK(rfl::get<lsp::MarkupContent>(hover->contents).value.find(name) != std::string::npos);
        auto items = cursor.getCompletions(":");
        auto item = std::ranges::find_if(items, [&](const CompletionHandle& item) {
            return item.m_item.label == name;
        });
        REQUIRE(item != items.end());
        item->resolve();
        REQUIRE(item->m_item.documentation);
        CHECK(rfl::get<lsp::MarkupContent>(*item->m_item.documentation).value.find(name) !=
              std::string::npos);
    }
}

TEST_CASE("Named class parameters navigate to the parameter declaration", "[generic-class]") {
    ServerHarness server;
    auto doc = server.openFile("generic.sv", R"(
package sample_pkg;
    class Generic #(parameter type T = int, parameter int WIDTH = 1);
    endclass
    typedef Generic#(.T(logic), .WIDTH(4)) value_t;
endpackage
)");
    for (const auto& name : {"T", "WIDTH"}) {
        CAPTURE(name);
        auto cursor = doc.before("." + std::string(name));
        ++cursor.m_offset;
        auto definitions = cursor.getDefinitions();
        REQUIRE(definitions.size() == 1);
        CHECK(definitions.front().targetSelectionRange.start ==
              doc.before(std::string(name) + " =").getPosition());
        auto definition = doc.getDefinitionInfoAt(cursor.m_offset);
        REQUIRE(definition);
        REQUIRE(definition->symbol());
        CHECK(definition->symbol()->name == name);
    }
}

TEST_CASE("FindSyntax") {
    /// Find the syntax at each location in the file
    ServerHarness server("");
    auto hdl = server.openFile("all.sv");

    SyntaxScanner scanner;
    scanner.scanDocument(hdl);
}

TEST_CASE("FindSymbolRef") {
    /// Find the referenced symbol at each location in the file, if any.
    ServerHarness server("");
    auto hdl = server.openFile("all.sv");

    SymbolRefScanner scanner;
    scanner.scanDocument(hdl);
}

TEST_CASE("FindSymbolRefHdl") {
    /// Find the referenced symbol at each location in the comms test file.
    ServerHarness server("");
    auto hdl = server.openFile("hdl_test.sv");

    SymbolRefScanner scanner;
    scanner.scanDocument(hdl);
}

TEST_CASE("FindSymbolRefMacro") {
    /// Find the referenced symbol at each location in the macro test file.
    ServerHarness server("macro_test");
    auto hdl = server.openFile("macros.svh");

    SymbolRefScanner scanner;
    scanner.scanDocument(hdl);
}

TEST_CASE("FindMultiSymbolRef") {
    ServerHarness server("multi_symbol");
    auto first = server.openFile("first.sv");
    first.save();
    auto second = server.openFile("second.sv");
    second.save();
    auto hdl = server.openFile("use.sv");

    SymbolRefScanner scanner(
        {hdl.after("import features::").m_offset, hdl.after("export features::").m_offset,
         hdl.after("modport endpoint(output ").m_offset, hdl.after("import task ").m_offset,
         hdl.after("module top;\n    import ").m_offset, hdl.after("leaf u(.").m_offset,
         hdl.before("duplicate d").m_offset, hdl.after("genvar ").m_offset,
         hdl.before("VALUE =").m_offset, hdl.after("VALUE = ").m_offset,
         hdl.after("`ifdef ").m_offset});
    scanner.scanDocument(hdl);
}

TEST_CASE("HoverAndGotoHierarchicalInterfaceTypeParameter") {
    ServerHarness server;

    auto doc = server.openFile("test.sv", R"(
typedef logic [7:0] payload_t;

interface stream_if #(
    parameter type data_type = logic
);
endinterface

module top;
    stream_if #(.data_type(payload_t)) decoded_event_fifo();
    localparam type resolved_t = type(decoded_event_fifo.data_type);
endmodule
)");

    auto declaration = doc.before("data_type = logic");
    auto use = doc.after("decoded_event_fifo.");
    auto definitions = use.getDefinitions();
    REQUIRE(definitions.size() == 1);
    CHECK(definitions.front().targetSelectionRange.start == declaration.getPosition());

    auto hover = doc.getHoverAt(use.m_offset);
    REQUIRE(hover);
    auto content = rfl::get<lsp::MarkupContent>(hover->contents).value;
    CHECK(content.find("Value: [`payload_t (aka logic[7:0])`](<file:") != std::string::npos);
}

TEST_CASE("GotoDefinition_UndefDirective") {
    ServerHarness server;

    auto doc = server.openFile("test.sv", R"(
`define MY_MACRO 42
module top;
    localparam int x = `MY_MACRO;
endmodule
`undef MY_MACRO
)");

    // Goto definition on MY_MACRO in the `undef should go to the `define
    auto cursor = doc.after("`undef ");
    auto defs = cursor.getDefinitions();
    REQUIRE(!defs.empty());

    // Should point to the `define line
    CHECK(defs[0].targetRange.start.line == 1);
}

TEST_CASE("GotoDefinition_IfdefDirective") {
    ServerHarness server;

    auto doc = server.openFile("test.sv", R"(
`define MY_MACRO 42
module top;
    localparam int x = `MY_MACRO;
endmodule
`ifdef MY_MACRO
`endif
)");

    // Goto definition on MY_MACRO in the `ifdef should go to the `define
    auto cursor = doc.after("`ifdef ");
    auto defs = cursor.getDefinitions();
    REQUIRE(!defs.empty());

    // Should point to the `define line
    CHECK(defs[0].targetRange.start.line == 1);
}

TEST_CASE("GotoDefinition_IfndefDirective") {
    ServerHarness server;

    auto doc = server.openFile("test.sv", R"(
`define GUARD 1
`ifndef GUARD
`endif
)");

    auto cursor = doc.after("`ifndef ");
    auto defs = cursor.getDefinitions();
    REQUIRE(!defs.empty());

    CHECK(defs[0].targetRange.start.line == 1);
}

TEST_CASE("GotoDefinition_IfdefUndefinedMacro") {
    ServerHarness server;

    auto doc = server.openFile("test.sv", R"(
`ifdef NONEXISTENT
`endif
)");

    auto cursor = doc.after("`ifdef ");
    auto defs = cursor.getDefinitions();
    CHECK(defs.empty());
}

TEST_CASE("GotoDefinition_HonorsLinkSupport") {
    auto checkResultType = [](std::optional<bool> linkSupport) {
        lsp::InitializeParams params;
        params.capabilities.textDocument.emplace();
        params.capabilities.textDocument->definition = lsp::DefinitionClientCapabilities{
            .linkSupport = linkSupport};
        ServerHarness server(std::move(params));

        auto doc = server.openFile("test.sv", R"(
module top;
    int value;
    initial value = value;
endmodule
)");
        auto cursor = doc.after("initial value = ");
        auto result = server.getDocDefinition(lsp::DefinitionParams{
            .textDocument = {.uri = doc.m_uri}, .position = cursor.getPosition()});

        if (linkSupport.value_or(false)) {
            CHECK(rfl::holds_alternative<std::vector<lsp::DefinitionLink>>(result));
        }
        else {
            CHECK(rfl::holds_alternative<lsp::Definition>(result));
            const auto& definition = rfl::get<lsp::Definition>(result);
            CHECK(rfl::holds_alternative<std::vector<lsp::Location>>(definition));
        }
    };

    checkResultType(std::nullopt);
    checkResultType(true);
}

TEST_CASE("GotoDefinition_AllIndexedModuleDefinitions") {
    ServerHarness server;

    auto first = server.openFile("first.sv", R"(
module duplicate #(parameter int FIRST_VALUE = 1);
endmodule
)");
    first.save();
    auto second = server.openFile("second.sv", R"(
module duplicate #(parameter int SECOND_VALUE = 2);
endmodule
)");
    second.save();

    auto use = server.openFile("use.sv", R"(
module top;
    duplicate u();
endmodule
)");
    auto cursor = use.before("duplicate u");

    auto defs = cursor.getDefinitions();
    REQUIRE(defs.size() == 2);
    CHECK(defs[0].targetUri != defs[1].targetUri);

    auto hover = use.getHoverAt(cursor.m_offset);
    REQUIRE(hover);
    auto content = rfl::get<lsp::MarkupContent>(hover->contents).value;
    CHECK(content.find("FIRST_VALUE") != std::string::npos);
    CHECK(content.find("SECOND_VALUE") != std::string::npos);
}

TEST_CASE("GotoDefinition_SemanticDefinitionExcludesWorkspaceNamesake") {
    ServerHarness server;

    auto indexed = server.openFile("indexed.sv", R"(
interface chosen_if #(parameter int INDEXED_VALUE = 1);
endinterface
)");
    indexed.save();

    auto use = server.openFile("use.sv", R"(
interface chosen_if #(parameter int LOCAL_VALUE = 2);
endinterface

module top(chosen_if port);
endmodule
)");
    auto cursor = use.after("module top(");

    auto defs = cursor.getDefinitions();
    REQUIRE(defs.size() == 1);
    CHECK(defs[0].targetUri == use.m_uri);

    auto hover = use.getHoverAt(cursor.m_offset);
    REQUIRE(hover);
    auto content = rfl::get<lsp::MarkupContent>(hover->contents).value;
    CHECK(content.find("LOCAL_VALUE") != std::string::npos);
    CHECK(content.find("INDEXED_VALUE") == std::string::npos);
}

TEST_CASE("GotoDefinition_MacroGeneratedModuleDefinition") {
    ServerHarness server;

    auto generated = server.openFile("generated.sv", R"(
`define DECLARE_DUPLICATE module duplicate #(parameter int MACRO_VALUE = 1); endmodule
`DECLARE_DUPLICATE
)");
    generated.save();
    auto declared = server.openFile("declared.sv", R"(
module duplicate #(parameter int DECLARED_VALUE = 2);
endmodule
)");
    declared.save();

    auto use = server.openFile("use.sv", R"(
module top;
    duplicate u();
endmodule
)");
    auto cursor = use.before("duplicate u");

    auto defs = cursor.getDefinitions();
    REQUIRE(defs.size() == 2);
    CHECK(defs[0].targetUri != defs[1].targetUri);

    auto hover = use.getHoverAt(cursor.m_offset);
    REQUIRE(hover);
    auto content = rfl::get<lsp::MarkupContent>(hover->contents).value;
    CHECK(content.find("MACRO_VALUE") != std::string::npos);
    CHECK(content.find("DECLARED_VALUE") != std::string::npos);
}

TEST_CASE("GotoDefinition_AllIndexedPackageDefinitions") {
    ServerHarness server;

    auto first = server.openFile("first_pkg.sv", R"(
package automatic duplicate_pkg;
    localparam int FIRST_VALUE = 1;
endpackage
)");
    first.save();
    auto second = server.openFile("second_pkg.sv", R"(
package static duplicate_pkg;
    localparam int SECOND_VALUE = 2;
endpackage
)");
    second.save();

    auto use = server.openFile("use_pkg.sv", R"(
module top;
    import duplicate_pkg::*;
endmodule
)");
    auto cursor = use.before("duplicate_pkg");

    auto defs = cursor.getDefinitions();
    REQUIRE(defs.size() == 2);
    CHECK(defs[0].targetUri != defs[1].targetUri);

    auto hover = use.getHoverAt(cursor.m_offset);
    REQUIRE(hover);
    auto content = rfl::get<lsp::MarkupContent>(hover->contents).value;
    CHECK(content.find("package automatic duplicate_pkg") != std::string::npos);
    CHECK(content.find("package static duplicate_pkg") != std::string::npos);
}

TEST_CASE("GotoDefinition_AllIndexedMacroDefinitions") {
    ServerHarness server;

    auto first = server.openFile("first_macro.sv", R"(
`define DUPLICATE_MACRO FIRST_VALUE
)");
    first.save();
    auto second = server.openFile("second_macro.sv", R"(
`define DUPLICATE_MACRO SECOND_VALUE
)");
    second.save();

    auto use = server.openFile("use_macro.sv", R"(
`ifdef DUPLICATE_MACRO
`endif
)");
    auto cursor = use.after("`ifdef ");

    auto defs = cursor.getDefinitions();
    REQUIRE(defs.size() == 2);
    CHECK(defs[0].targetUri != defs[1].targetUri);

    auto hover = use.getHoverAt(cursor.m_offset);
    REQUIRE(hover);
    auto content = rfl::get<lsp::MarkupContent>(hover->contents).value;
    CHECK(content.find("FIRST_VALUE") != std::string::npos);
    CHECK(content.find("SECOND_VALUE") != std::string::npos);
}

TEST_CASE("LoadTransitivePackages") {
    /// Find the referenced symbol at each location in files with circular package dependencies.
    /// Tests the queue-based cycle detection while loading dependent trees.
    ServerHarness server("repo1"); // Use repo1 as workspace folder
    auto hdl = server.openFile("cycle_test.sv");

    SymbolRefScanner scanner;
    scanner.scanDocument(hdl);
}

TEST_CASE("FindReferencesAllTokens_all.sv") {
    /// Find references at each location in all.sv
    ServerHarness server("");
    auto hdl = server.openFile("all.sv");

    ReferencesScanner scanner(server);
    scanner.scanDocument(hdl);
}

TEST_CASE("FindReferencesAllTokens_references_test.sv") {
    /// Find references at each location in references_test.sv
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("references_test.sv");

    ReferencesScanner scanner(server);
    scanner.scanDocument(hdl);
}

TEST_CASE("FindReferencesAllTokens_modules.sv") {
    /// Find references at each location in modules.sv
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("modules.sv");

    ReferencesScanner scanner(server);
    scanner.scanDocument(hdl);
}

TEST_CASE("FindReferencesAllTokens_classes.sv") {
    /// Find references at each location in classes.sv
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("classes.sv");

    ReferencesScanner scanner(server);
    scanner.scanDocument(hdl);
}

TEST_CASE("FindReferencesModuleCrossfile.sv") {
    /// Find references at each location in classes.sv
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("macro_crossfile.sv");

    ReferencesScanner scanner(server);
    scanner.scanDocument(hdl);
}

TEST_CASE("FindReferencesAllTokens_struct_enum_refs.sv") {
    /// Find references at each location in struct_enum_refs.sv
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("struct_enum_refs.sv");

    ReferencesScanner scanner(server);
    scanner.scanDocument(hdl);
}

TEST_CASE("FindReferencesAllTokens_crossfile_pkg.sv") {
    /// Find references at each location in crossfile_pkg.sv
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("crossfile_pkg.sv");

    ReferencesScanner scanner(server);
    scanner.scanDocument(hdl);
}

TEST_CASE("FindReferencesAllTokens_crossfile_module.sv") {
    /// Find references at each location in crossfile_module.sv
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("crossfile_module.sv");

    ReferencesScanner scanner(server);
    scanner.scanDocument(hdl);
}

TEST_CASE("GotoDefinition_IncludeDirective") {
    ServerHarness server;

    server.openFile("payload.svh", R"(class payload;
endclass
)");

    auto doc = server.openFile("pkg.sv", R"(package pkg;
    `include "payload.svh"
endpackage
)");

    // On the directive, on the gap after it, and on the file name
    for (const auto& anchor :
         {std::string("    `inc"), std::string("`include"), std::string("`include \"pay")}) {
        auto cursor = doc.after(anchor);
        auto result = server.getDocDefinition(lsp::DefinitionParams{
            .textDocument = {.uri = doc.m_uri}, .position = cursor.getPosition()});

        REQUIRE(rfl::holds_alternative<lsp::Definition>(result));
        const auto& definition = rfl::get<lsp::Definition>(result);
        REQUIRE(rfl::holds_alternative<std::vector<lsp::Location>>(definition));

        const auto& locations = rfl::get<std::vector<lsp::Location>>(definition);
        REQUIRE(locations.size() == 1);
        CHECK(locations[0].uri.getPath().ends_with("payload.svh"));
    }
}

TEST_CASE("GotoDefinition_RepeatedGuardedIncludes") {
    const std::string header =
        GENERATE("`ifndef PAYLOAD_SVH\n`define PAYLOAD_SVH\nclass payload; endclass\n`endif\n",
                 "`pragma once\nclass payload; endclass\n");
    auto root = fs::weakly_canonical(fs::temp_directory_path()) /
                fmt::format("slang_guarded_includes_{}", slang::OS::getpid());
    fs::create_directories(root / "headers");
    slang::ScopeGuard cleanup([&] { fs::remove_all(root); });
    ServerHarness server(lsp::InitializeParams{
        .workspaceFolders = {{lsp::WorkspaceFolder{URI::fromFile(root), "guarded_includes"}}}});
    auto config = server.getConfig();
    config.incdirs = std::vector<std::string>{"headers"};
    REQUIRE(server.loadConfig(config));
    auto payload = server.openFile("headers/payload.svh", header);
    auto wrapper = server.openFile("wrapper.svh", "`include \"payload.svh\"\n");
    auto doc = server.openFile("pkg.sv", R"(`define HEADER "payload.svh"
package pkg;
    `include `HEADER
    `include "wrapper.svh"
    `include "payload.svh"
    `include "missing.svh"
endpackage
)");

    for (auto cursor :
         {doc.after("    `inc"), doc.after("`include \"pay"), wrapper.after("`inc")}) {
        auto info = server.m_driver->getDefinitionInfoAt(cursor.getUri(), cursor.getPosition());
        REQUIRE(info);
        CHECK(info == server.m_driver->getDefinitionInfoAt(cursor.getUri(), cursor.getPosition()));
        auto definitions = cursor.getDefinitions();
        REQUIRE(definitions.size() == 1);
        CHECK(definitions.front().targetUri == payload.m_uri);
        CHECK(definitions.front().targetSelectionRange == lsp::Range{});
        auto hover = server.getDocHover(
            {.textDocument = {cursor.getUri()}, .position = cursor.getPosition()});
        REQUIRE(hover);
        CHECK(rfl::get<lsp::MarkupContent>(hover->contents).value ==
              "### payload.svh\n\n---\n\n" +
                  fs::path("headers/payload.svh").make_preferred().string());
    }

    auto missing = doc.after("`include \"miss");
    CHECK(missing.getDefinitions().empty());
    CHECK_FALSE(doc.getHoverAt(missing.m_offset));
}

TEST_CASE("GotoDrivers_JumpsToDrivers") {
    ServerHarness server;

    auto doc = server.openFile("test.sv", R"(
module top(input logic clk);
    logic a, b, c;
    assign a = 1'b1;
    always_comb b = a;
    always_ff @(posedge clk) c <= b;
    initial $display(a, b, c);
endmodule
)");

    auto checkDriver = [&](const std::string& use, const std::string& driver) {
        auto drivers = doc.after(use).getDrivers();
        CAPTURE(use);
        REQUIRE(drivers.size() == 1);
        CHECK(drivers[0].uri == doc.m_uri);
        CHECK(drivers[0].range.start == doc.before(driver).getPosition());
    };
    checkDriver("$display(", "a = 1'b1");
    checkDriver("$display(a, ", "b = a");
    checkDriver("$display(a, b, ", "c <= b");

    // Not a driven value
    CHECK(doc.before("top(").getDrivers().empty());
}

TEST_CASE("GotoDrivers_MultipleDrivers") {
    ServerHarness server;

    auto doc = server.openFile("test.sv", R"(
module top(input logic sel);
    logic [1:0] value;
    always_comb begin
        value[0] = sel;
        value[1] = !sel;
    end
    assign value[1] = 1'b0;
endmodule
)");

    auto drivers = doc.after("logic [1:0] ").getDrivers();
    REQUIRE(drivers.size() == 3);
    CHECK(drivers[0].range.start == doc.before("value[0] =").getPosition());
    CHECK(drivers[1].range.start == doc.before("value[1] =").getPosition());
    CHECK(drivers[2].range.start == doc.after("assign ").getPosition());
}

TEST_CASE("GotoDrivers_FollowsOutputPortDriver") {
    ServerHarness server;

    auto doc = server.openFile("test.sv", R"(
module leaf(output logic data);
    always_comb data = 1'b1;
endmodule

module top(output logic value);
    leaf u(.data(value));
endmodule
)");

    auto drivers = doc.after("output logic val").getDrivers();
    REQUIRE(drivers.size() == 2);
    CHECK(drivers[0].range.start == doc.after(".data(").getPosition());
    CHECK(drivers[1].range.start == doc.before("data = 1'b1").getPosition());
}

TEST_CASE("GotoDrivers_ImplicitPortConnection") {
    ServerHarness server;

    auto doc = server.openFile("test.sv", R"(
module in_leaf(input logic data);
endmodule

module out_leaf(output logic result);
    always_comb result = 1'b0;
endmodule

module top;
    logic data, result;
    assign data = 1'b1;
    in_leaf i(.data);
    out_leaf o(.result);
endmodule
)");

    // The connection under the cursor is not its own driver
    auto drivers = doc.after("i(.da").getDrivers();
    REQUIRE(drivers.size() == 1);
    CHECK(drivers[0].range.start == doc.before("data = 1'b1").getPosition());

    drivers = doc.after("o(.res").getDrivers();
    REQUIRE(drivers.size() == 1);
    CHECK(drivers[0].range.start == doc.before("result = 1'b0").getPosition());
}

TEST_CASE("GotoDrivers_InputPortJumpsToParentConnection") {
    ServerHarness server;

    auto doc = server.openFile("test.sv", R"(
module leaf(input logic data);
    logic copy;
    assign copy = data;
endmodule

module open_leaf(input logic open_data);
    logic open_copy;
    assign open_copy = open_data;
endmodule

module explicit_leaf(.port_a(internal_a));
    input logic internal_a;
    logic explicit_copy;
    assign explicit_copy = internal_a;
endmodule

module top(input logic value);
    leaf u(.data(value));
    open_leaf o(.open_data());
    explicit_leaf e(.port_a(value));
    logic top_copy;
    assign top_copy = value;
endmodule
)");

    auto drivers = doc.after("assign copy = ").getDrivers();
    REQUIRE(drivers.size() == 1);
    CHECK(drivers[0].range.start == doc.after("u(.data(").getPosition());

    // Non-ANSI explicit port
    drivers = doc.after("assign explicit_copy = ").getDrivers();
    REQUIRE(drivers.size() == 1);
    CHECK(drivers[0].range.start == doc.after("e(.port_a(").getPosition());

    // Unconnected port and top-level input port have no driver
    CHECK(doc.after("assign open_copy = ").getDrivers().empty());
    CHECK(doc.after("assign top_copy = ").getDrivers().empty());
}

TEST_CASE("GotoDrivers_InputPortUsesActiveInstanceAcrossFiles") {
    ServerHarness server("goto_drivers_input_port");
    server.setBuildFile("design.f");

    auto leaf = server.openFile("leaf.sv");
    auto top = server.openFile("top.sv");
    auto checkConnection = [&](const std::string& instance, const std::string& connection) {
        REQUIRE(server.setActiveInstance(instance));
        auto drivers = leaf.after("assign copy = ").getDrivers();
        CAPTURE(instance);
        REQUIRE(drivers.size() == 1);
        CHECK(drivers[0].uri == top.m_uri);
        CHECK(drivers[0].range.start == top.after(connection).getPosition());
    };
    checkConnection("top.u0", "u0(.data(");
    checkConnection("top.u1", "u1(.data(");
}
