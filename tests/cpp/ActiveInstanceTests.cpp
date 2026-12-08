// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT

#include "utils/ServerHarness.h"
#include <algorithm>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>

#include "slang/util/OS.h"
#include "slang/util/ScopeGuard.h"

TEST_CASE("EditingDocumentsPreservesActiveInstanceHover") {
    ServerHarness server("active_interface_port_hover");
    server.setBuildFile("design.f");

    auto doc = server.openFile("logger.sv");
    auto interfaceDoc = server.openFile("valid_data.sv");
    auto valueParameter = doc.before("width,");
    auto typeParameter = doc.before("data_t\n");
    auto signal = doc.before("typed_data;");
    auto interfaceWidth = doc.after("data_bus.");
    auto interfacePort = doc.before("data_bus\n");
    auto interfaceValueParameter = interfaceDoc.before("width = 1");
    auto interfaceTypeParameter = interfaceDoc.before("payload_t = logic");
    auto getHoverContent = [&](const Cursor& cursor) {
        auto hover = doc.getHoverAt(cursor.m_offset);
        REQUIRE(hover);
        return rfl::get<lsp::MarkupContent>(hover->contents).value;
    };
    auto getInterfaceHoverContent = [&](const Cursor& cursor) {
        auto hover = interfaceDoc.getHoverAt(cursor.m_offset);
        REQUIRE(hover);
        return rfl::get<lsp::MarkupContent>(hover->contents).value;
    };

    REQUIRE(server.setActiveInstance("top.tap8"));
    doc.append("\n");
    doc.publishChanges();

    CHECK(getHoverContent(valueParameter).find("Value: `8`") != std::string::npos);
    CHECK(getHoverContent(typeParameter).find("Value: `byte`") != std::string::npos);
    auto signalHover = getHoverContent(signal);
    CHECK(signalHover.find("Width: `8`") != std::string::npos);
    CHECK(signalHover.find("Driven by continuous assignment") != std::string::npos);
    CHECK(getHoverContent(interfaceWidth).find("Value: `8`") != std::string::npos);
    CHECK(getHoverContent(interfacePort).find("Connected to [`top.bus8`](<file:") !=
          std::string::npos);

    auto signalInfo = doc.getDefinitionInfoAt(signal.m_offset);
    REQUIRE(signalInfo);
    auto* signalTarget = std::get_if<server::DefinitionInfo::SymbolTarget>(
        &signalInfo->primaryTarget());
    REQUIRE(signalTarget);
    CHECK(signalTarget->symbol->getHierarchicalPath() == "top.tap8.typed_data");

    REQUIRE(server.setActiveInstance("top.wrapper8.tap.data_bus"));
    auto forwardedPortHover = getHoverContent(interfacePort);
    auto connectionSummary = forwardedPortHover.find("Connected to ");
    REQUIRE(connectionSummary != std::string::npos);
    CHECK(forwardedPortHover.find("Connected to ", connectionSummary + 1) == std::string::npos);

    interfaceDoc.append("\n");
    interfaceDoc.publishChanges();

    CHECK(getInterfaceHoverContent(interfaceValueParameter).find("Value: `8`") !=
          std::string::npos);
    CHECK(getInterfaceHoverContent(interfaceTypeParameter).find("Value: `byte`") !=
          std::string::npos);
}

TEST_CASE("InlayHintsShowActiveInstanceParameterValues") {
    ServerHarness server("active_instance_hover");
    server.setBuildFile("design.f");

    auto doc = server.openFile("leaf.sv");
    auto checkValues = [&](std::string_view instancePath, std::string_view width,
                           std::string_view enabled, std::string_view doubleWidth) {
        REQUIRE(server.setActiveInstance(std::string(instancePath)));
        auto hints = doc.getAllInlayHints();
        REQUIRE(hints.size() == 3);
        CHECK(rfl::get<std::string>(hints[0].label) == width);
        CHECK(rfl::get<std::string>(hints[1].label) == enabled);
        CHECK(rfl::get<std::string>(hints[2].label) == doubleWidth);
        CHECK(hints[0].position == doc.after("parameter int WIDTH").getPosition());
        CHECK(hints[1].position == doc.after("parameter bit ENABLED").getPosition());
        CHECK(hints[2].position == doc.after("localparam int DOUBLE_WIDTH").getPosition());
    };

    checkValues("top.leaf8", "8", "0", "16");
    checkValues("top.leaf16", "16", "1", "32");

    doc.append("\n");
    doc.publishChanges();
    checkValues("top.leaf8", "8", "0", "16");
}

TEST_CASE("EditingActiveInstanceRebindsTypeParameterToShallowCompilation") {
    std::string instancePath;
    SECTION("Direct package type") {
        instancePath = "top.selected_leaf";
    }
    SECTION("Local alias of package type") {
        instancePath = "top.aliased_leaf";
    }
    SECTION("Chain of local aliases") {
        instancePath = "top.chained_leaf";
    }
    SECTION("Alias forwarded through a type parameter") {
        instancePath = "top.wrapper.inst";
    }

    ServerHarness server("active_instance_type_parameter");
    server.setBuildFile("design.f");

    auto doc = server.openFile("leaf.sv");
    REQUIRE(doc.getDiagnostics().empty());
    REQUIRE(server.setActiveInstance(instancePath));

    doc.append("\n");
    doc.publishChanges();

    CHECK(doc.getDiagnostics().empty());
}

TEST_CASE("EditingActiveInstancePreservesParentLocalType") {
    ServerHarness server("active_instance_type_parameter");
    server.setBuildFile("design.f");

    auto doc = server.openFile("passthrough.sv");
    REQUIRE(server.setActiveInstance("top.local_leaf"));
    auto* instance = server.m_driver->comp->getActiveInstanceSymbol("passthrough");
    REQUIRE(instance);
    auto* designType = instance->body.lookupName("T");
    REQUIRE(designType);

    doc.append("\n");
    doc.publishChanges();

    CHECK(doc.getDiagnostics().empty());
    auto* shallowType = doc.doc->getAnalysis()->getCompilation()->getRoot().lookupName(
        "passthrough.T");
    REQUIRE(shallowType);
    CHECK(shallowType->as<slang::ast::Type>().isEnum());
    CHECK(&shallowType->as<slang::ast::Type>().getCanonicalType() ==
          &designType->as<slang::ast::Type>().getCanonicalType());
}

TEST_CASE("ActiveInstanceDiagnosticsUseOverriddenStructType") {
    ServerHarness server("active_instance_member_access");
    SECTION("Source file") {
        server.setBuildFile("design.f");
    }
    SECTION("Library file") {
        server.setBuildFile("library.f");
    }

    auto doc = server.openFile("child.sv");
    REQUIRE(server.setActiveInstance("top.selected"));
    CHECK(doc.doc->getAnalysis()->getSemanticDiagnostics().empty());
    doc.append("\n");
    doc.publishChanges();
    CHECK(doc.getDiagnostics().empty());

    // A real member error must still be diagnosed in the selected struct type.
    doc.after("item.valid").write("_missing");
    doc.publishChanges();
    auto diagnostics = doc.getDiagnostics();
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics.front().message.find("valid_missing") != std::string::npos);
}

TEST_CASE("DefinitionScopeUsesActiveInstanceOverrides") {
    ServerHarness server("active_instance_member_access");
    server.setBuildFile("design.f");

    // child is instantiated here, so its definition scope comes from a synthetic instance.
    auto doc = server.openFile("top.sv");
    REQUIRE(server.setActiveInstance("top.selected"));
    auto analysis = doc.doc->getAnalysis();
    auto& compilation = *analysis->getCompilation();
    auto* definition = compilation.tryGetDefinition("child", compilation.getRoot()).definition;
    REQUIRE(definition);
    auto* scope = analysis->getScopeFromSym(definition);
    REQUIRE(scope);
    auto* type = scope->lookupName("T");
    REQUIRE(type);
    CHECK(type->as<slang::ast::Type>().isStruct());
}

TEST_CASE("BuildFileDiagnosticsUsePreferredInstanceWithoutSelection") {
    ServerHarness server("active_instance_member_access");
    server.setBuildFile("design.f");
    auto doc = server.openFile("child.sv");
    CHECK(doc.getDiagnostics().empty());
}

TEST_CASE("StandaloneDiagnosticsStillCheckDefaultType") {
    ServerHarness server("active_instance_member_access");
    auto doc = server.openFile("child.sv");
    auto diagnostics = doc.getDiagnostics();
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics.front().message == "invalid member access for type 'T' (aka 'logic')");
}

TEST_CASE("GotoDefinitionSelectsReferencedActiveInstance") {
    ServerHarness server("active_interface_port_hover");
    server.setBuildFile("design.f");

    auto declarations = server.openFile("logger.sv");
    auto top = server.openFile("top.sv");
    auto moduleDeclaration = declarations.after("module ");
    auto parameterDeclaration = declarations.after("parameter int ");
    auto portDeclaration = declarations.before("data_in,");

    auto checkGoto = [&](Cursor reference, const Cursor& declaration,
                         std::optional<std::string_view> expectedDesignPath = std::nullopt) {
        REQUIRE(server.setActiveInstance("top.tap16"));

        auto definitions = reference.getDefinitions();
        CHECK(std::ranges::any_of(definitions, [&](const auto& definition) {
            return definition.targetUri == declaration.getUri() &&
                   definition.targetSelectionRange.start == declaration.getPosition();
        }));

        REQUIRE_FALSE(server.client.m_activeInstanceChanges.empty());
        auto changed = server.client.m_activeInstanceChanges.front();
        server.client.m_activeInstanceChanges.pop_front();
        CHECK(changed.hierPath == "top.tap8");
        CHECK(changed.interactionSource == SlangLspClient::InteractionSource::editor);

        auto active = server.getActiveInstance("StageTap");
        REQUIRE(active);
        CHECK(active->instPath == "top.tap8");

        if (expectedDesignPath) {
            auto info = reference.m_doc.getDefinitionInfoAt(reference.m_offset);
            REQUIRE(info);
            REQUIRE(info->symbol());
            CHECK(info->symbol()->getHierarchicalPath() == *expectedDesignPath);
        }
    };

    auto tap8Module = top.before("StageTap #(.width(8)");
    checkGoto(tap8Module, moduleDeclaration);
    checkGoto(tap8Module.after("#(."), parameterDeclaration, "top.tap8.width");
    checkGoto(top.after("tap8(\n        ."), portDeclaration, "top.tap8.data_in");
}

TEST_CASE("ActivateInstanceCommandNotifiesClientAndOnlyGotoOpensEditor") {
    ServerHarness server("active_instance_hover");
    server.setBuildFile("design.f");

    auto activate = [&](std::string hierPath, SlangLspClient::InteractionSource source) {
        auto params = SlangLspClient::ActivateInstanceParams{
            .hierPath = std::move(hierPath),
            .interactionSource = source,
        };
        auto result = server.executeCommand({
            .command = "slang.activateInstance",
            .arguments = std::vector<lsp::LSPAny>{rfl::to_generic<rfl::UnderlyingEnums>(params)},
        });
        REQUIRE(result);
        auto activated = rfl::from_generic<bool>(*result);
        REQUIRE(activated);
        CHECK(*activated);
        return params;
    };

    auto selected = activate("top.leaf16", SlangLspClient::InteractionSource::codeLensSelect);
    auto active = server.getActiveInstance("leaf");
    REQUIRE(active);
    CHECK(active->instPath == "top.leaf16");
    REQUIRE(server.client.m_activeInstanceChanges.size() == 1);
    CHECK(server.client.m_activeInstanceChanges.front().hierPath == selected.hierPath);
    CHECK(server.client.m_activeInstanceChanges.front().interactionSource ==
          selected.interactionSource);
    CHECK(server.client.m_showDocuments.empty());

    auto opened = activate("top.leaf8",
                           SlangLspClient::InteractionSource::codeLensGotoInstantiation);
    active = server.getActiveInstance("leaf");
    REQUIRE(active);
    CHECK(active->instPath == "top.leaf8");
    REQUIRE(server.client.m_activeInstanceChanges.size() == 2);
    CHECK(server.client.m_activeInstanceChanges.back().hierPath == opened.hierPath);
    CHECK(server.client.m_activeInstanceChanges.back().interactionSource ==
          opened.interactionSource);
    REQUIRE(server.client.m_showDocuments.size() == 1);
    CHECK(server.client.m_showDocuments.front().takeFocus);
}

TEST_CASE("RefreshDropsMissingActiveInstance") {
    ServerHarness server("active_instance_hover");
    server.setBuildFile("design.f");

    auto top = server.openFile("top.sv");
    REQUIRE(server.setActiveInstance("top.leaf16"));

    top.replaceAll(R"(
module top;
    leaf #(.WIDTH(8), .ENABLED(1'b0)) leaf8();
endmodule
)");
    top.save();

    auto active = server.getActiveInstance("leaf");
    REQUIRE(active);
    CHECK(active->instPath == "top.leaf8");
}

TEST_CASE("ActiveDesignRequestsTolerateParameterizedClassMembers") {
    auto root = fs::weakly_canonical(fs::temp_directory_path()) /
                fmt::format("slang_param_class_{}", slang::OS::getpid());
    fs::create_directories(root);
    slang::ScopeGuard cleanup([&] {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    });
    const std::string text = R"(module m #(parameter N = 1);
  class c #(N);
  endclass
endmodule
)";
    std::ofstream(root / "m.sv") << text;
    ServerHarness server(lsp::InitializeParams{
        .workspaceFolders = {{lsp::WorkspaceFolder{URI::fromFile(root), "param_class"}}}});
    server.setTopLevel((root / "m.sv").string());

    auto doc = server.openFile("m.sv", text);
    lsp::TextDocumentIdentifier id{.uri = doc.doc->getURI()};
    auto classParam = doc.after("class c #(").getPosition();

    CHECK_NOTHROW(server.getDocInlayHint(
        {.textDocument = id, .range = {.start = {0, 0}, .end = doc.end().getPosition()}}));
    std::optional<lsp::Hover> hover;
    REQUIRE_NOTHROW(hover = server.getDocHover({.textDocument = id, .position = classParam}));
    REQUIRE(hover);
    // Falls back to the shallow symbol instead of failing the request.
    CHECK(rfl::get<lsp::MarkupContent>(hover->contents).value.find("**Parameter** `N`") !=
          std::string::npos);
}
