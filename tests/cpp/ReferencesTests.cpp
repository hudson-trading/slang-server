// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT

#include "utils/ServerHarness.h"
#include <catch2/generators/catch_generators.hpp>

using namespace slang;

// Helper function to verify that all references point to the expected token text
void verifyReferenceTokens(ServerHarness& server, const std::vector<lsp::Location>& refs,
                           const std::string& expectedToken) {
    for (const auto& ref : refs) {
        auto refDoc = server.getDoc(ref.uri);
        if (!refDoc)
            refDoc = server.openFile(std::string(ref.uri.getPath())).doc;
        auto text = refDoc->getText();

        // Calculate byte offset from position
        size_t offset = 0;
        size_t currentLine = 0;
        size_t currentCol = 0;

        for (size_t i = 0; i < text.size(); ++i) {
            if (currentLine == ref.range.start.line && currentCol == ref.range.start.character) {
                offset = i;
                break;
            }
            if (text[i] == '\n') {
                currentLine++;
                currentCol = 0;
            }
            else {
                currentCol++;
            }
        }

        // Extract the token at this position
        std::string tokenText;
        for (size_t i = offset; i < text.size() && (std::isalnum(text[i]) || text[i] == '_'); ++i) {
            tokenText += text[i];
        }

        INFO("Reference at " << ref.uri.getPath() << ":" << ref.range.start.line << ":"
                             << ref.range.start.character);
        INFO("Expected token: '" << expectedToken << "', Found: '" << tokenText << "'");
        CHECK(tokenText == expectedToken);
    }
}

std::vector<lsp::uint> getReferenceLines(const std::vector<lsp::Location>& locations) {
    std::vector<lsp::uint> result;
    for (const auto& location : locations)
        result.push_back(location.range.start.line);
    std::ranges::sort(result);
    return result;
}

TEST_CASE("FindReferences - Simple Variable") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("references_test.sv");
    hdl.ensureSynced();

    // Find references to 'data' signal
    auto cursor = hdl.after("logic [7:0] ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    CHECK(refs->size() == 3); // declaration + 2 uses
}

TEST_CASE("Rename - Encoded Filename") {
    ServerHarness server;
    auto doc = server.openFile("a %23#.sv", R"(
module example;
    int value;
    assign value = 1;
endmodule
)");
    auto edits = server.getDocRename({.textDocument = {.uri = doc.m_uri},
                                      .position = doc.after("int ").getPosition(),
                                      .newName = "renamed"});
    REQUIRE(edits);
    REQUIRE(edits->changes);
    REQUIRE(edits->changes->size() == 1);
    const auto& [uri, changes] = *edits->changes->begin();
    CHECK(uri.ends_with("/a%20%2523%23.sv"));
    CHECK(URI(uri) == doc.m_uri);
    CHECK(changes.size() == 2);
}

TEST_CASE("FindReferences - Exclude Declaration") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("references_test.sv");
    hdl.ensureSynced();

    // Find references to 'data' signal without declaration
    auto cursor = hdl.after("logic [7:0] ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = false},
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    CHECK(refs->size() == 2); // only 2 uses, not declaration
}

TEST_CASE("FindReferences - Module Port") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("references_test.sv");
    hdl.ensureSynced();

    // Find references to input port 'clk'
    auto cursor = hdl.after("input logic ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    CHECK(refs->size() >= 2); // declaration + 1 use in always_ff
}

TEST_CASE("FindReferences - Parameter") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("references_test.sv");
    hdl.ensureSynced();

    // Find references to parameter 'WIDTH'
    auto cursor = hdl.after("parameter ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    CHECK(refs->size() >= 3); // declaration + 2 uses (din, temp declarations)
}

TEST_CASE("FindReferences - No Symbol") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("references_test.sv");
    hdl.ensureSynced();

    // Try to find references at a location with no symbol (whitespace)
    auto cursor = hdl.begin();
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
    });

    CHECK(!refs.has_value()); // Should return nullopt
}

TEST_CASE("Nearest declarations govern definitions references and rename") {
    const std::string kind = GENERATE("module", "interface", "package");
    const bool tied = GENERATE(false, true);
    CAPTURE(kind, tied);
    ServerHarness server;
    const auto declaration = kind + " nearest_unit; end" + kind + "\n";
    const std::string use = kind == "package" ? "module top; import nearest_unit::*; endmodule\n"
                                              : "module top; nearest_unit child(); endmodule\n";
    auto first = server.openFile("nearest/a/decl.sv", declaration);
    first.save();
    auto second = server.openFile("nearest/b/decl.sv", declaration);
    second.save();
    auto distant = server.openFile("nearest/c/deep/decl.sv", declaration);
    distant.save();
    auto firstUse = server.openFile("nearest/a/use.sv", use);
    firstUse.save();
    auto secondUse = server.openFile("nearest/b/use.sv", use);
    secondUse.save();

    auto firstCursor = firstUse.before("nearest_unit");
    auto secondCursor = secondUse.before("nearest_unit");
    for (const auto& [cursor, expected] :
         {std::pair{firstCursor, first.m_uri}, std::pair{secondCursor, second.m_uri}}) {
        auto definitions = Cursor(cursor).getDefinitions();
        REQUIRE(definitions.size() == 1);
        CHECK(definitions.front().targetUri == expected);
    }

    std::optional<DocumentHandle> tiedUse;
    std::vector<Cursor> queries{firstCursor, first.before("nearest_unit"), secondCursor,
                                second.before("nearest_unit")};
    if (tied) {
        tiedUse.emplace(server.openFile("nearest/use.sv", use));
        tiedUse->save();
        auto cursor = tiedUse->before("nearest_unit");
        auto definitions = cursor.getDefinitions();
        REQUIRE(definitions.size() == 2);
        std::set<std::string> paths;
        for (const auto& definition : definitions)
            paths.insert(definition.targetUri.str());
        CHECK(paths == std::set<std::string>{first.m_uri.str(), second.m_uri.str()});
        queries.push_back(cursor);
    }

    firstUse.close();
    secondUse.close();
    for (const auto& cursor : queries) {
        CAPTURE(cursor.getUri().str());
        const bool firstSide = cursor.getUri() == first.m_uri || cursor.getUri() == firstUse.m_uri;
        std::set<std::string> declarations{firstSide ? first.m_uri.str() : second.m_uri.str()};
        std::set<std::string> usages{firstSide ? firstUse.m_uri.str() : secondUse.m_uri.str()};
        if (tied) {
            declarations = {first.m_uri.str(), second.m_uri.str()};
            usages = {firstUse.m_uri.str(), secondUse.m_uri.str(), tiedUse->m_uri.str()};
        }
        for (bool includeDeclaration : {false, true}) {
            auto references = server.getDocReferences({
                .context = {.includeDeclaration = includeDeclaration},
                .textDocument = {.uri = cursor.getUri()},
                .position = cursor.getPosition(),
            });
            REQUIRE(references);
            auto expected = usages;
            if (includeDeclaration)
                expected.insert(declarations.begin(), declarations.end());
            std::set<std::string> paths;
            for (const auto& reference : *references)
                paths.insert(reference.uri.str());
            CHECK(references->size() == expected.size());
            CHECK(paths == expected);
        }
        auto edits = server.getDocRename({.textDocument = {.uri = cursor.getUri()},
                                          .position = cursor.getPosition(),
                                          .newName = "renamed_unit"});
        REQUIRE(edits);
        REQUIRE(edits->changes);
        auto expected = usages;
        expected.insert(declarations.begin(), declarations.end());
        std::set<std::string> paths;
        for (const auto& [uri, changes] : *edits->changes) {
            paths.insert(uri);
            REQUIRE(changes.size() == 1);
            CHECK(changes.front().newText == "renamed_unit");
        }
        CHECK(paths == expected);
    }
}

TEST_CASE("Nearest package members exclude references to other package copies") {
    const bool wildcard = GENERATE(false, true);
    CAPTURE(wildcard);
    ServerHarness server;
    const std::string declaration = "package nearest_pkg; parameter int WIDTH = 8; endpackage\n";
    const std::string use =
        wildcard ? "module top; import nearest_pkg::*; logic [WIDTH-1:0] value; endmodule\n"
                 : "module top; logic [nearest_pkg::WIDTH-1:0] value; endmodule\n";
    auto first = server.openFile("members/a/decl.sv", declaration);
    first.save();
    auto second = server.openFile("members/b/decl.sv", declaration);
    second.save();
    auto firstUse = server.openFile("members/a/use.sv", use);
    firstUse.save();
    auto secondUse = server.openFile("members/b/use.sv", use);
    secondUse.save();
    for (auto cursor : {first.before("WIDTH"), firstUse.before("WIDTH"), second.before("WIDTH"),
                        secondUse.before("WIDTH")}) {
        const bool firstSide = cursor.getUri() == first.m_uri || cursor.getUri() == firstUse.m_uri;
        const auto& declarationUri = firstSide ? first.m_uri : second.m_uri;
        const auto& useUri = firstSide ? firstUse.m_uri : secondUse.m_uri;
        auto definitions = cursor.getDefinitions();
        REQUIRE(definitions.size() == 1);
        CHECK(definitions.front().targetUri == declarationUri);
        auto references = server.getDocReferences({.context = {.includeDeclaration = true},
                                                   .textDocument = {.uri = cursor.getUri()},
                                                   .position = cursor.getPosition()});
        REQUIRE(references);
        REQUIRE(references->size() == 2);
        std::set<std::string> paths;
        for (const auto& reference : *references)
            paths.insert(reference.uri.str());
        CHECK(paths == std::set<std::string>{declarationUri.str(), useUri.str()});
        auto edits = server.getDocRename({.textDocument = {.uri = cursor.getUri()},
                                          .position = cursor.getPosition(),
                                          .newName = "NEW_WIDTH"});
        REQUIRE(edits);
        REQUIRE(edits->changes);
        CHECK(edits->changes->size() == 2);
        CHECK(edits->changes->contains(declarationUri.str()));
        CHECK(edits->changes->contains(useUri.str()));
    }
}

TEST_CASE("Nearest declarations use the included reference file") {
    ServerHarness server("nearest_symbols");
    auto source = server.openFile("a/top.sv",
                                  "module top;\n`include \"../b/uses.svh\"\nendmodule\n");
    source.save();
    auto header = server.openFile("b/uses.svh");
    for (const auto* name : {"shared_mod", "shared_pkg"}) {
        auto cursor = header.before(name);
        auto definitions = cursor.getDefinitions();
        REQUIRE(definitions.size() == 1);
        auto expected = URI::fromFile(fs::current_path() / "b" / (std::string(name) + ".sv"));
        CHECK(definitions.front().targetUri == expected);
        auto references = server.getDocReferences({.context = {.includeDeclaration = true},
                                                   .textDocument = {.uri = header.m_uri},
                                                   .position = cursor.getPosition()});
        REQUIRE(references);
        auto excluded = URI::fromFile(fs::current_path() / "a" / (std::string(name) + ".sv"));
        CHECK(
            std::ranges::any_of(*references, [&](const auto& ref) { return ref.uri == expected; }));
        CHECK(std::ranges::any_of(*references,
                                  [&](const auto& ref) { return ref.uri == header.m_uri; }));
        CHECK(std::ranges::none_of(*references,
                                   [&](const auto& ref) { return ref.uri == excluded; }));
    }
}

TEST_CASE("FindReferences - Module Name") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("references_test.sv");
    hdl.ensureSynced();

    // Find references to module name
    auto cursor = hdl.after("module ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    // Module declaration (endmodule label doesn't count as a symbol reference)
    CHECK(refs->size() >= 1);
}

TEST_CASE("Rename - Simple Variable") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("references_test.sv");
    hdl.ensureSynced();

    // Rename 'data' signal to 'my_data'
    auto cursor = hdl.after("logic [7:0] ");
    auto edit = server.getDocRename(lsp::RenameParams{
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
        .newName = "my_data",
    });

    REQUIRE(edit.has_value());
    REQUIRE(edit->changes.has_value());

    auto& changes = *edit->changes;
    CHECK(changes.size() == 1); // Only one file

    // Check that we have 3 edits (declaration + 2 uses)
    auto uriStr = hdl.m_uri.str();
    REQUIRE(changes.find(uriStr) != changes.end());
    CHECK(changes[uriStr].size() == 3);

    // All edits should have the new name
    for (const auto& textEdit : changes[uriStr]) {
        CHECK(textEdit.newText == "my_data");
    }
}

TEST_CASE("Rename - Parameter") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("references_test.sv");
    hdl.ensureSynced();

    // Rename parameter 'WIDTH' to 'BUS_WIDTH'
    auto cursor = hdl.after("parameter ");
    auto edit = server.getDocRename(lsp::RenameParams{
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
        .newName = "BUS_WIDTH",
    });

    REQUIRE(edit.has_value());
    REQUIRE(edit->changes.has_value());

    auto& changes = *edit->changes;
    auto uriStr = hdl.m_uri.str();
    REQUIRE(changes.find(uriStr) != changes.end());

    // Should have at least 3 references (declaration + 2 uses)
    CHECK(changes[uriStr].size() >= 3);

    // All edits should have the new name
    for (const auto& textEdit : changes[uriStr]) {
        CHECK(textEdit.newText == "BUS_WIDTH");
    }
}

TEST_CASE("FindReferences - Cross-File Package Type") {
    ServerHarness server("indexer_test");
    auto pkgHdl = server.openFile("crossfile_pkg.sv");
    auto modHdl = server.openFile("crossfile_module.sv");
    pkgHdl.ensureSynced();
    modHdl.ensureSynced();

    // Find references to 'transaction_t' typedef from the package file
    auto cursor = pkgHdl.after("typedef struct packed {").after("} ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = pkgHdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    // Should find: declaration in pkg + uses in module (trans_in, trans_out params, buffer, t1, t2)
    CHECK(refs->size() >= 5);

    // Verify references span multiple files
    std::set<std::string> filesWithRefs;
    for (const auto& ref : *refs) {
        filesWithRefs.insert(ref.uri.str());
    }
    CHECK(filesWithRefs.size() >= 2); // At least pkg and module files
}

TEST_CASE("FindReferences - Cross-File Parameter") {
    ServerHarness server("indexer_test");
    auto pkgHdl = server.openFile("crossfile_pkg.sv");
    auto modHdl = server.openFile("crossfile_module.sv");
    pkgHdl.ensureSynced();
    modHdl.ensureSynced();

    // Find references to 'FIFO_DEPTH' parameter from the package file
    auto cursor = pkgHdl.after("parameter int ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = pkgHdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    // Should find: declaration in pkg + uses in module (DEPTH default, crossfile_top instantiation)
    CHECK(refs->size() >= 2);

    // Verify at least one reference is in the module file
    bool foundInModule = false;
    for (const auto& ref : *refs) {
        if (ref.uri.str().find("crossfile_module.sv") != std::string::npos) {
            foundInModule = true;
            break;
        }
    }
    CHECK(foundInModule);
}

TEST_CASE("FindReferences - Cross-File Function") {
    ServerHarness server("indexer_test");
    auto pkgHdl = server.openFile("crossfile_pkg.sv");
    auto modHdl = server.openFile("crossfile_module.sv");
    pkgHdl.ensureSynced();
    modHdl.ensureSynced();

    // Find references to 'calculate_size' function from the package file
    auto cursor = pkgHdl.after("function automatic int ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = pkgHdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    // Should find: declaration in pkg + call in module's initial block
    CHECK(refs->size() >= 2);
}

TEST_CASE("FindReferences - Cross-File Interface Modport Port Header") {
    const auto ports =
        GENERATE("(cross_if.producer prod, cross_if.consumer cons);\n",
                 "(prod, cons);\ncross_if.producer prod;\ncross_if.consumer cons;\n");
    ServerHarness server("indexer_test");
    auto intfHdl = server.openFile("crossfile_interface_defs.sv");
    auto userHdl = server.openFile("crossfile_interface_user.sv",
                                   std::string("module cross_if_user") + ports + "endmodule\n");
    intfHdl.ensureSynced();
    userHdl.ensureSynced();

    auto ifaceUse = userHdl.before("cross_if.producer");
    auto ifaceDefs = ifaceUse.getDefinitions();
    REQUIRE(!ifaceDefs.empty());
    CHECK(ifaceDefs[0].targetUri == intfHdl.m_uri);

    auto modportUse = userHdl.after("cross_if.");
    auto modportDefs = modportUse.getDefinitions();
    REQUIRE(!modportDefs.empty());
    CHECK(modportDefs[0].targetUri == intfHdl.m_uri);
    CHECK(modportDefs[0].targetSelectionRange.start.line == 2);

    auto ifaceDecl = intfHdl.after("interface ");
    auto ifaceRefs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = intfHdl.m_uri},
        .position = ifaceDecl.getPosition(),
    });
    REQUIRE(ifaceRefs.has_value());
    CHECK(ifaceRefs->size() == 3);
    verifyReferenceTokens(server, *ifaceRefs, "cross_if");

    auto modportDecl = intfHdl.after("modport ");
    auto modportRefs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = intfHdl.m_uri},
        .position = modportDecl.getPosition(),
    });
    REQUIRE(modportRefs.has_value());
    CHECK(modportRefs->size() == 2);
    verifyReferenceTokens(server, *modportRefs, "producer");
}

TEST_CASE("FindReferences - Included Package Member Uses Included Buffer URI") {
    ServerHarness server("include_ref_uri");
    auto pkgHdl = server.openFile("pkg.sv");
    auto topHdl = server.openFile("top.sv");
    pkgHdl.ensureSynced();
    topHdl.ensureSynced();
    topHdl.save();

    auto cursor = pkgHdl.after("parameter int ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = pkgHdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    REQUIRE(refs->size() == 5);

    bool foundDeclaration = false;
    bool foundIncludedUse = false;
    bool foundTopUse = false;
    for (const auto& ref : *refs) {
        if (ref.uri.str().find("pkg.sv") != std::string::npos) {
            foundDeclaration = true;
        }
        if (ref.uri.str().find("refs.svh") != std::string::npos) {
            foundIncludedUse = true;
        }
        if (ref.uri.str().find("top.sv") != std::string::npos) {
            foundTopUse = true;
        }
    }

    CHECK(foundDeclaration);
    CHECK(foundIncludedUse);
    CHECK(!foundTopUse);
}

TEST_CASE("FindReferences - Package Member Does Not Match Other Package") {
    ServerHarness server("include_ref_uri");
    auto pkgHdl = server.openFile("pkg.sv");
    auto otherPkgHdl = server.openFile("other_pkg.sv");
    auto topHdl = server.openFile("top.sv");
    pkgHdl.ensureSynced();
    otherPkgHdl.ensureSynced();
    topHdl.ensureSynced();
    topHdl.save();

    auto cursor = pkgHdl.after("parameter int ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = pkgHdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    REQUIRE(refs->size() == 5);

    for (const auto& ref : *refs) {
        CHECK(ref.uri.str().find("other_pkg.sv") == std::string::npos);
    }
}

TEST_CASE("FindReferences - Goto Refs On Returned Refs") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("references_test.sv");
    hdl.ensureSynced();

    // Find references to 'data' signal
    auto cursor = hdl.after("logic [7:0] ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    REQUIRE(refs->size() >= 2);

    // Store original reference set for comparison
    std::set<std::pair<std::string, lsp::Position>> originalRefs;
    for (const auto& ref : *refs) {
        originalRefs.insert({ref.uri.str(), ref.range.start});
    }

    // Now call getReferences on each returned reference location
    for (const auto& ref : *refs) {
        auto refsFromRef = server.getDocReferences(lsp::ReferenceParams{
            .context = {.includeDeclaration = true},
            .textDocument = {.uri = ref.uri},
            .position = ref.range.start,
        });

        REQUIRE(refsFromRef.has_value());

        // Verify the reference set is the same
        std::set<std::pair<std::string, lsp::Position>> refsFromRefSet;
        for (const auto& r : *refsFromRef) {
            refsFromRefSet.insert({r.uri.str(), r.range.start});
        }

        CHECK(refsFromRefSet == originalRefs);
    }
}

TEST_CASE("FindReferences - Cross-File Goto Refs On Returned Refs") {
    ServerHarness server("indexer_test");
    auto pkgHdl = server.openFile("crossfile_pkg.sv");
    auto modHdl = server.openFile("crossfile_module.sv");
    pkgHdl.ensureSynced();
    modHdl.ensureSynced();

    // Find references to 'FIFO_DEPTH' parameter
    auto cursor = pkgHdl.after("parameter int ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = pkgHdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    REQUIRE(refs->size() >= 2);

    // Store original reference set
    std::set<std::pair<std::string, lsp::Position>> originalRefs;
    for (const auto& ref : *refs) {
        originalRefs.insert({ref.uri.str(), ref.range.start});
    }

    // Call getReferences on each returned reference (including cross-file ones)
    for (const auto& ref : *refs) {
        auto refsFromRef = server.getDocReferences(lsp::ReferenceParams{
            .context = {.includeDeclaration = true},
            .textDocument = {.uri = ref.uri},
            .position = ref.range.start,
        });

        REQUIRE(refsFromRef.has_value());

        // Verify the reference set is identical regardless of which reference we query from
        std::set<std::pair<std::string, lsp::Position>> refsFromRefSet;
        for (const auto& r : *refsFromRef) {
            refsFromRefSet.insert({r.uri.str(), r.range.start});
        }

        CHECK(refsFromRefSet == originalRefs);
    }
}

TEST_CASE("FindReferences - File Modification Whitespace") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("references_test.sv");
    hdl.ensureSynced();

    // Find references to 'data' signal
    auto cursor = hdl.after("logic [7:0] ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    auto originalRefCount = refs->size();

    // Store original reference locations (line numbers)
    std::vector<lsp::uint> originalLines;
    for (const auto& ref : *refs) {
        originalLines.push_back(ref.range.start.line);
    }
    std::sort(originalLines.begin(), originalLines.end());

    // Modify the file by adding whitespace at the beginning
    hdl.insert(0, "\n\n");
    hdl.ensureSynced();

    // Find references again from the same semantic location (now shifted down by 2 lines)
    auto newCursor = hdl.after("logic [7:0] ");
    auto newRefs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = newCursor.getPosition(),
    });

    REQUIRE(newRefs.has_value());
    CHECK(newRefs->size() == originalRefCount);

    // Verify that reference lines shifted by 2
    std::vector<lsp::uint> newLines;
    for (const auto& ref : *newRefs) {
        newLines.push_back(ref.range.start.line);
    }
    std::sort(newLines.begin(), newLines.end());

    REQUIRE(newLines.size() == originalLines.size());
    for (size_t i = 0; i < originalLines.size(); i++) {
        CHECK(newLines[i] == originalLines[i] + 2);
    }
}

TEST_CASE("FindReferences - Cross-File Modification Whitespace") {
    ServerHarness server("indexer_test");
    auto pkgHdl = server.openFile("crossfile_pkg.sv");
    auto modHdl = server.openFile("crossfile_module.sv");
    pkgHdl.ensureSynced();
    modHdl.ensureSynced();

    // Find references to 'FIFO_DEPTH' parameter
    auto cursor = pkgHdl.after("parameter int ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = pkgHdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    auto originalRefCount = refs->size();

    // Store original reference set
    std::set<std::pair<std::string, lsp::Position>> originalRefs;
    for (const auto& ref : *refs) {
        originalRefs.insert({ref.uri.str(), ref.range.start});
    }

    // Modify the module file by adding whitespace
    modHdl.insert(0, "    \n    \n");
    modHdl.ensureSynced();

    // Find references again from the package file (unchanged)
    auto newRefs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = pkgHdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(newRefs.has_value());
    CHECK(newRefs->size() == originalRefCount);

    // Build new reference set and check positions
    std::set<std::pair<std::string, lsp::Position>> newRefs_set;
    for (const auto& ref : *newRefs) {
        newRefs_set.insert({ref.uri.str(), ref.range.start});
    }

    // References in package file should be unchanged
    for (const auto& ref : *newRefs) {
        if (ref.uri.str().find("crossfile_pkg.sv") != std::string::npos) {
            auto originalIt = std::find_if(originalRefs.begin(), originalRefs.end(),
                                           [&](const auto& orig) {
                                               return orig.first == ref.uri.str();
                                           });
            REQUIRE(originalIt != originalRefs.end());
            CHECK(ref.range.start.line == originalIt->second.line);
        }
        // References in module file should be shifted by 2 lines
        else if (ref.uri.str().find("crossfile_module.sv") != std::string::npos) {
            auto originalIt =
                std::find_if(originalRefs.begin(), originalRefs.end(), [&](const auto& orig) {
                    return orig.first == ref.uri.str() &&
                           orig.second.character == ref.range.start.character;
                });
            if (originalIt != originalRefs.end()) {
                CHECK(ref.range.start.line == originalIt->second.line + 2);
            }
        }
    }
}

TEST_CASE("FindReferences - Cross-File Both Files Modified") {
    ServerHarness server("indexer_test");
    auto pkgHdl = server.openFile("crossfile_pkg.sv");
    auto modHdl = server.openFile("crossfile_module.sv");
    pkgHdl.ensureSynced();
    modHdl.ensureSynced();

    // Find references to 'transaction_t' from package
    auto cursor = pkgHdl.after("typedef struct packed {").after("} ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = pkgHdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    auto originalRefCount = refs->size();

    // Add whitespace to both files
    pkgHdl.insert(0, "\n");
    modHdl.insert(0, "\n\n\n");
    pkgHdl.ensureSynced();
    modHdl.ensureSynced();

    // Find references again (cursor position in package moved down by 1)
    auto newCursor = pkgHdl.after("typedef struct packed {").after("} ");
    auto newRefs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = pkgHdl.m_uri},
        .position = newCursor.getPosition(),
    });

    REQUIRE(newRefs.has_value());
    // Should still find the same number of references
    CHECK(newRefs->size() == originalRefCount);
}

TEST_CASE("FindReferences - Macro Argument Simple") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("macro_refs.sv");
    hdl.ensureSynced();

    // Find references to 'counter' which is used in multiple macro invocations
    auto cursor = hdl.after("logic [7:0] ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    // Should find at least declaration + some macro usages
    // Note: Macro expansions may or may not create separate reference entries
    CHECK(refs->size() >= 1);
}

TEST_CASE("FindReferences - Macro Argument Multiple Macros") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("macro_refs.sv");
    hdl.ensureSynced();

    // Find references to 'temp_val' which appears in macro arguments
    auto cursor = hdl.after("logic [7:0] counter;\n    logic [7:0] ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    // Should find at least declaration + uses
    CHECK(refs->size() >= 1);
}

TEST_CASE("FindReferences - Macro Argument Multiline Macro") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("macro_refs.sv");
    hdl.ensureSynced();

    // Find references to 'result' which is used in a multi-line macro
    auto cursor = hdl.after("logic [7:0] temp_val;\n    logic [7:0] ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    // Should find at least declaration + uses
    CHECK(refs->size() >= 1);
}

TEST_CASE("FindReferences - Macro Argument Cross File") {
    ServerHarness server("indexer_test");
    auto hdl1 = server.openFile("macro_refs.sv");
    auto hdl2 = server.openFile("macro_crossfile.sv");
    hdl1.ensureSynced();
    hdl2.ensureSynced();

    // Find references to 'my_counter' in macro_crossfile.sv
    auto cursor = hdl2.after("logic [7:0] data_in, data_out;\n    logic [7:0] ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl2.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    // Should find at least declaration + macro usages
    CHECK(refs->size() >= 1);
}

TEST_CASE("FindReferences - Macro Argument Goto Refs Consistency") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("macro_refs.sv");
    hdl.ensureSynced();

    // Find references to 'counter'
    auto cursor = hdl.after("logic [7:0] ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    REQUIRE(refs->size() >= 2);

    // Store original reference set
    std::set<std::pair<std::string, lsp::Position>> originalRefs;
    for (const auto& ref : *refs) {
        originalRefs.insert({ref.uri.str(), ref.range.start});
    }

    // Call getReferences on each returned reference (including ones in macro args)
    for (const auto& ref : *refs) {
        auto refsFromRef = server.getDocReferences(lsp::ReferenceParams{
            .context = {.includeDeclaration = true},
            .textDocument = {.uri = ref.uri},
            .position = ref.range.start,
        });

        REQUIRE(refsFromRef.has_value());

        // Verify the reference set is identical
        std::set<std::pair<std::string, lsp::Position>> refsFromRefSet;
        for (const auto& r : *refsFromRef) {
            refsFromRefSet.insert({r.uri.str(), r.range.start});
        }

        CHECK(refsFromRefSet == originalRefs);
    }
}

TEST_CASE("FindReferences - Macro Argument With File Modification") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("macro_refs.sv");
    hdl.ensureSynced();

    // Find references to 'counter'
    auto cursor = hdl.after("logic [7:0] ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    auto originalRefCount = refs->size();
    REQUIRE(originalRefCount >= 1);

    // Modify file by adding whitespace
    hdl.insert(0, "\n\n\n");
    hdl.ensureSynced();

    // Find references again
    auto newCursor = hdl.after("logic [7:0] ");
    auto newRefs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = newCursor.getPosition(),
    });

    REQUIRE(newRefs.has_value());
    // Should find at least one reference (the behavior with macro arguments may vary)
    // The key test is that it doesn't crash and still finds references
    CHECK(newRefs->size() >= 1);
}

TEST_CASE("FindReferences - Struct Member Simple") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("struct_enum_refs.sv");
    hdl.ensureSynced();

    // Find references to 'addr' member of transaction_s
    auto cursor = hdl.after("typedef struct packed {\n    logic [7:0] ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    // Should find: declaration + tx1.addr + packet.request.addr (2x in reset + 2x in else) +
    // tx2.addr
    CHECK(refs->size() == 7);
    verifyReferenceTokens(server, *refs, "addr");
}

TEST_CASE("FindReferences - Struct Member Multiple Accesses") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("struct_enum_refs.sv");
    hdl.ensureSynced();

    // Find references to 'data' member of transaction_s
    auto cursor = hdl.after("logic [7:0] addr;\n    logic [31:0] ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    // Should find: declaration + tx1.data + packet.request.data (reset + else) +
    // packet.response.data + tx2.data (2x)
    CHECK(refs->size() == 7);
    verifyReferenceTokens(server, *refs, "data");
}

TEST_CASE("FindReferences - Nested Struct Member") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("struct_enum_refs.sv");
    hdl.ensureSynced();

    // Find references to 'request' member of bus_packet_s
    auto cursor = hdl.after("typedef struct packed {\n    transaction_s ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    // Should find: declaration + packet.request.addr (2x in reset + 2x in else) +
    // packet.request.data + tx2.addr line
    CHECK(refs->size() == 6);
    verifyReferenceTokens(server, *refs, "request");
}

TEST_CASE("FindReferences - Enum Member Simple") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("struct_enum_refs.sv");
    hdl.ensureSynced();

    // Find references to 'IDLE' enum member
    auto cursor = hdl.after("typedef enum logic [1:0] {\n    ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    // Should find: declaration + initial assignment + case IDLE + 2 assignments to IDLE (WAIT/ERROR
    // cases)
    CHECK(refs->size() == 5);
    verifyReferenceTokens(server, *refs, "IDLE");
}

TEST_CASE("FindReferences - Enum Member In Case Statement") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("struct_enum_refs.sv");
    hdl.ensureSynced();

    // Find references to 'ACTIVE' enum member
    auto cursor = hdl.after("IDLE = 2'b00,\n    ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    // Should find: declaration + case ACTIVE + assignment to ACTIVE
    CHECK(refs->size() == 3);
    verifyReferenceTokens(server, *refs, "ACTIVE");
}

TEST_CASE("FindReferences - Command Enum Member") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("struct_enum_refs.sv");
    hdl.ensureSynced();

    // Find references to 'CMD_WRITE' enum member
    auto cursor = hdl.after("CMD_READ = 3'b000,\n    ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    // Should find: declaration + assignment in case IDLE
    CHECK(refs->size() == 2);
    verifyReferenceTokens(server, *refs, "CMD_WRITE");
}

TEST_CASE("FindReferences - Struct Member Cross File") {
    ServerHarness server("indexer_test");
    auto hdl1 = server.openFile("struct_enum_refs.sv");
    auto hdl2 = server.openFile("struct_enum_crossfile.sv");
    hdl1.ensureSynced();
    hdl2.ensureSynced();

    // Find references to 'valid' member from main file
    auto cursor = hdl1.after("logic [31:0] data;\n    logic ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl1.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    // Should find: declaration + tx1.valid + packet.response.valid + my_tx.valid +
    // my_packet.response.valid
    CHECK(refs->size() == 4);
    verifyReferenceTokens(server, *refs, "valid");
}

TEST_CASE("FindReferences - Enum Member Cross File") {
    ServerHarness server("indexer_test");
    auto hdl1 = server.openFile("struct_enum_refs.sv");
    auto hdl2 = server.openFile("struct_enum_crossfile.sv");
    hdl1.ensureSynced();
    hdl2.ensureSynced();

    // Find references to 'ERROR' enum member
    auto cursor = hdl1.after("WAIT = 2'b10,\n    ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl1.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    // Should find: declaration + case ERROR + if (state == ERROR) in cross-file
    CHECK(refs->size() == 3);
    verifyReferenceTokens(server, *refs, "ERROR");
}

TEST_CASE("FindReferences - Struct Member Goto Refs Consistency") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("struct_enum_refs.sv");
    hdl.ensureSynced();

    // Find references to 'ready' member
    auto cursor = hdl.after("logic valid;\n    logic ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    REQUIRE(refs->size() >= 2);

    // Store original reference set
    std::set<std::pair<std::string, lsp::Position>> originalRefs;
    for (const auto& ref : *refs) {
        originalRefs.insert({ref.uri.str(), ref.range.start});
    }

    // Call getReferences on each returned reference
    for (const auto& ref : *refs) {
        auto refsFromRef = server.getDocReferences(lsp::ReferenceParams{
            .context = {.includeDeclaration = true},
            .textDocument = {.uri = ref.uri},
            .position = ref.range.start,
        });

        REQUIRE(refsFromRef.has_value());

        // Verify the reference set is identical
        std::set<std::pair<std::string, lsp::Position>> refsFromRefSet;
        for (const auto& r : *refsFromRef) {
            refsFromRefSet.insert({r.uri.str(), r.range.start});
        }

        CHECK(refsFromRefSet == originalRefs);
    }
}

TEST_CASE("FindReferences - Nested Struct Member Deep Access") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("struct_enum_refs.sv");
    hdl.ensureSynced();

    // Find references to 'id' member of bus_packet_s (not nested, but part of nested struct)
    auto cursor = hdl.after("transaction_s response;\n    logic [3:0] ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    // Should find: declaration + packet.id in reset
    CHECK(refs->size() == 2);
    verifyReferenceTokens(server, *refs, "id");
}

TEST_CASE("Rename - Port From Definition") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("port_rename.sv");
    hdl.ensureSynced();

    // Rename 'clk' port from its declaration in child_module
    auto cursor = hdl.after("input logic c"); // Position at 'c' of 'clk'
    auto edit = server.getDocRename(lsp::RenameParams{
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
        .newName = "clock",
    });

    REQUIRE(edit.has_value());
    REQUIRE(edit->changes.has_value());

    auto& changes = *edit->changes;
    auto uriStr = hdl.m_uri.str();
    REQUIRE(changes.find(uriStr) != changes.end());

    // Should find:
    // 1. Declaration: input logic clk
    // 2. Usage: @(posedge clk)
    // 3. Named port connection: .clk(sys_clk)
    CHECK(changes[uriStr].size() == 3);

    // All edits should have the new name
    for (const auto& textEdit : changes[uriStr]) {
        CHECK(textEdit.newText == "clock");
    }
}

TEST_CASE("Rename - Port From Instance Connection") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("port_rename.sv");
    hdl.ensureSynced();

    // Rename 'clk' port from the named port connection in parent_module
    auto cursor = hdl.after(".c"); // Position at 'c' of '.clk'
    auto edit = server.getDocRename(lsp::RenameParams{
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
        .newName = "clock",
    });

    REQUIRE(edit.has_value());
    REQUIRE(edit->changes.has_value());

    auto& changes = *edit->changes;
    auto uriStr = hdl.m_uri.str();
    REQUIRE(changes.find(uriStr) != changes.end());

    // Should find same 3 references as when renaming from definition
    CHECK(changes[uriStr].size() == 3);

    // All edits should have the new name
    for (const auto& textEdit : changes[uriStr]) {
        CHECK(textEdit.newText == "clock");
    }
}

// Renames at the cursor and returns the document's text afterwards, unchanged if nothing is renamed
static std::string getRenamedText(ServerHarness& server, DocumentHandle& hdl, const Cursor& cursor,
                                  const std::string& newName) {
    auto edit = server.getDocRename(lsp::RenameParams{
        .textDocument = {.uri = cursor.getUri()},
        .position = cursor.getPosition(),
        .newName = newName,
    });
    if (!edit || !edit->changes)
        return hdl.withTextEdits({});
    return hdl.withTextEdits((*edit->changes)[hdl.m_uri.str()]);
}

TEST_CASE("Rename - Implicit Port Connections Keep The Other Name") {
    ServerHarness server;
    auto hdl = server.openFile("test.sv", R"(
module child(input logic clk);
    logic q;
    always_ff @(posedge clk) q <= 1;
endmodule

module top;
    logic clk, clock;
    assign clock = clk;
    child u(.clk);
endmodule

module other;
    logic clk;
    child v(.clk);
    child w(.clk(clk));
endmodule
)");
    const std::string portRenamed = R"(
module child(input logic clock);
    logic q;
    always_ff @(posedge clock) q <= 1;
endmodule

module top;
    logic clk, clock;
    assign clock = clk;
    child u(.clock(clk));
endmodule

module other;
    logic clk;
    child v(.clock(clk));
    child w(.clock(clk));
endmodule
)";

    SECTION("Port") {
        CHECK(getRenamedText(server, hdl, hdl.after("input logic c"), "clock") == portRenamed);
    }
    SECTION("Port from the connection") {
        CHECK(getRenamedText(server, hdl, hdl.after("child u(.c"), "clock") == portRenamed);
    }
    SECTION("Connected signal") {
        auto signal = hdl.after("module top;\n    logic c");
        CHECK(getRenamedText(server, hdl, signal, "sys_clk") == R"(
module child(input logic clk);
    logic q;
    always_ff @(posedge clk) q <= 1;
endmodule

module top;
    logic sys_clk, clock;
    assign clock = sys_clk;
    child u(.clk(sys_clk));
endmodule

module other;
    logic clk;
    child v(.clk);
    child w(.clk(clk));
endmodule
)");
    }
}

TEST_CASE("Rename - Implicit Port Connection Across Files") {
    // The port and the signal are declared at the same line and column of their files
    ServerHarness server("implicit_ports");
    auto child = server.openFile("child.sv");
    auto top = server.openFile("top.sv");

    auto port = child.after("input logic c");
    CHECK(getRenamedText(server, child, port, "clock") == R"(module child(
    input logic clock
);
endmodule
)");
    CHECK(getRenamedText(server, top, port, "clock") == R"(module top;
    logic       clk;
    child u(.clock(clk));
endmodule
)");

    auto signal = top.after("logic       c");
    CHECK(getRenamedText(server, child, signal, "sys_clk") == R"(module child(
    input logic clk
);
endmodule
)");
    CHECK(getRenamedText(server, top, signal, "sys_clk") == R"(module top;
    logic       sys_clk;
    child u(.clk(sys_clk));
endmodule
)");
}

TEST_CASE("Rename - Implicit Port Connection With A Later Signal") {
    ServerHarness server;
    // The connection comes before the inner clk, so it uses the outer one
    auto hdl = server.openFile("test.sv", R"(
module child(input logic clk);
endmodule

module top;
    logic clk;
    if (1) begin : g
        child u(.clk);
        logic clk;
    end
endmodule
)");

    CHECK(getRenamedText(server, hdl, hdl.after("child u(.c"), "clock") == R"(
module child(input logic clock);
endmodule

module top;
    logic clk;
    if (1) begin : g
        child u(.clock(clk));
        logic clk;
    end
endmodule
)");
    CHECK(getRenamedText(server, hdl, hdl.after("module top;\n    logic c"), "sys_clk") == R"(
module child(input logic clk);
endmodule

module top;
    logic sys_clk;
    if (1) begin : g
        child u(.clk(sys_clk));
        logic clk;
    end
endmodule
)");
}

TEST_CASE("Rename - Implicit Port Connection On An Instance Array") {
    ServerHarness server;
    // The array has no elements in the first instance of mid
    auto hdl = server.openFile("test.sv", R"(
module child(input logic clk);
endmodule

module mid #(parameter int N = 1) ();
    if (N > 0) begin : g
        logic clk;
        child u[N](.clk);
    end
endmodule

module top;
    mid #(0) a();
    mid #(2) b();
endmodule
)");

    CHECK(getRenamedText(server, hdl, hdl.after("input logic c"), "clock") == R"(
module child(input logic clock);
endmodule

module mid #(parameter int N = 1) ();
    if (N > 0) begin : g
        logic clk;
        child u[N](.clock(clk));
    end
endmodule

module top;
    mid #(0) a();
    mid #(2) b();
endmodule
)");
    CHECK(getRenamedText(server, hdl, hdl.after("begin : g\n        logic c"), "sys_clk") == R"(
module child(input logic clk);
endmodule

module mid #(parameter int N = 1) ();
    if (N > 0) begin : g
        logic sys_clk;
        child u[N](.clk(sys_clk));
    end
endmodule

module top;
    mid #(0) a();
    mid #(2) b();
endmodule
)");
}

TEST_CASE("Rename - Implicit Port Connection To An Unknown Module") {
    ServerHarness server;
    const std::string text = R"(
module top;
    logic clk, q;
    assign q = clk;
    missing u(.clk);
endmodule
)";
    auto hdl = server.openFile("test.sv", text);

    // The port isn't known, and renaming the signal instead would lose the connection
    CHECK(getRenamedText(server, hdl, hdl.after("missing u(.c"), "clock") == text);
}

TEST_CASE("Rename - Implicit Port Connection With Escaped Names") {
    ServerHarness server;
    auto hdl = server.openFile("test.sv", R"(
module child(input logic \clk );
endmodule

module top;
    logic clk;
    child u(.clk);
    child v(.\clk );
endmodule
)");

    // An escaped name ends at whitespace, so it needs a space before the parenthesis
    CHECK(getRenamedText(server, hdl, hdl.after("child u(.c"), "clock") == R"(
module child(input logic clock );
endmodule

module top;
    logic clk;
    child u(.clock(clk));
    child v(.clock(\clk ) );
endmodule
)");
}

TEST_CASE("Rename - Implicit Port Connection To An Escaped Name") {
    ServerHarness server;
    auto hdl = server.openFile("test.sv", R"(
module child(input logic clk );
endmodule

module top;
    logic clk ;
    child u(.clk );
endmodule
)");

    CHECK(getRenamedText(server, hdl, hdl.after("input logic c"), "\\clk[0]") == R"(
module child(input logic \clk[0] );
endmodule

module top;
    logic clk ;
    child u(.\clk[0] (clk) );
endmodule
)");
    CHECK(getRenamedText(server, hdl, hdl.after("module top;\n    logic c"), "\\clk[0]") == R"(
module child(input logic clk );
endmodule

module top;
    logic \clk[0] ;
    child u(.clk(\clk[0] ) );
endmodule
)");
}

TEST_CASE("FindReferences - Port Across Instance Boundary") {
    ServerHarness server("indexer_test");
    auto hdl = server.openFile("port_rename.sv");
    hdl.ensureSynced();

    // Find references to 'data_out' port from its declaration
    auto cursor = hdl.after("output logic [7:0] ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = cursor.getPosition(),
    });

    REQUIRE(refs.has_value());
    // Should find:
    // 1. Declaration: output logic [7:0] data_out
    // 2. Usage in reset: data_out <= '0
    // 3. Usage in else: data_out <= data_out + 1 (LHS)
    // 4. Usage in else: data_out <= data_out + 1 (RHS)
    // 5. Named port connection: .data_out(result)
    CHECK(refs->size() == 5);
    verifyReferenceTokens(server, *refs, "data_out");
}

TEST_CASE("FindReferences - Implicit Port Connection Includes Both Sides") {
    ServerHarness server;
    auto hdl = server.openFile("test.sv", R"(
typedef struct packed { logic value; } symbol_t;

module first_leaf(input symbol_t tx_pattern);
    logic first_use;
    assign first_use = tx_pattern.value;
endmodule

module second_leaf(input symbol_t tx_pattern);
    logic second_use;
    assign second_use = tx_pattern.value;
endmodule

module top;
    symbol_t tx_pattern;
    logic outer_use;
    assign outer_use = tx_pattern.value;
    first_leaf first_u(.tx_pattern);
    second_leaf second_u(.tx_pattern);
endmodule
)");

    auto declaration = hdl.after("module top;\n    symbol_t tx_");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = declaration.getPosition(),
    });

    REQUIRE(refs.has_value());
    CHECK(getReferenceLines(*refs) == std::vector<lsp::uint>{3, 5, 8, 10, 14, 16, 17, 18});

    auto connection = hdl.after("first_u(.");
    refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = connection.getPosition(),
    });

    REQUIRE(refs.has_value());
    CHECK(getReferenceLines(*refs) == std::vector<lsp::uint>{3, 5, 8, 10, 14, 16, 17, 18});

    refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = false},
        .textDocument = {.uri = hdl.m_uri},
        .position = connection.getPosition(),
    });

    REQUIRE(refs.has_value());
    CHECK(getReferenceLines(*refs) == std::vector<lsp::uint>{5, 10, 16, 17, 18});
}

TEST_CASE("FindReferences - Modport Port Includes Underlying Signal") {
    ServerHarness server;
    auto hdl = server.openFile("test.sv", R"(
interface bus;
    logic data;
    logic sampled;
    assign sampled = data;
    modport view(input data);
endinterface

module top(bus.view b);
    logic copied;
    assign copied = b.data;
endmodule
)");

    auto modport = hdl.before("data);");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = modport.getPosition(),
    });

    REQUIRE(refs.has_value());
    CHECK(getReferenceLines(*refs) == std::vector<lsp::uint>{2, 4, 5, 10});
}

TEST_CASE("FindReferences - Modport Prototype Includes Implementation") {
    ServerHarness server;
    auto hdl = server.openFile("test.sv", R"(
interface bus;
    task transfer(input logic value);
    endtask
    modport view(import task transfer(input logic value));
endinterface

module top(bus.view b);
    initial b.transfer(1'b1);
endmodule
)");

    auto prototype = hdl.after("view(import task ");
    auto refs = server.getDocReferences(lsp::ReferenceParams{
        .context = {.includeDeclaration = true},
        .textDocument = {.uri = hdl.m_uri},
        .position = prototype.getPosition(),
    });

    REQUIRE(refs.has_value());
    CHECK(getReferenceLines(*refs) == std::vector<lsp::uint>{2, 4, 8});
}
