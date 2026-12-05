-- wait for hierarchy to finish resolving
---@param buf_name string
local function wait_on(buf_name)
   local lines

   local buf = nil
   local win = nil
   for _, candidate_win in ipairs(vim.api.nvim_list_wins()) do
      local this_buf = vim.api.nvim_win_get_buf(candidate_win)
      local this_name = vim.api.nvim_buf_get_name(this_buf)

      if string.find(this_name, buf_name, 1, true) then
         buf = this_buf
         win = candidate_win
         break
      end
   end
   assert(buf)

   local success, _ = vim.wait(5000, function()
      lines = vim.api.nvim_buf_get_lines(buf, 0, -1, false)
      if #lines < 1 then
         return false
      end
      for _, line in ipairs(lines) do
         if string.find(line, "Loading ") then
            return false
         end
      end
      return true
   end)
   assert(success, lines)

   return lines, win
end

local function find_line(lines, text)
   for index, line in ipairs(lines) do
      if string.find(line, text, 1, true) then
         return index
      end
   end
   error("Could not find line containing " .. text)
end

local function press_key(win, line, key)
   vim.api.nvim_set_current_win(win)
   vim.api.nvim_win_set_cursor(win, { line, 0 })
   local mapping = vim.fn.maparg(key, "n", false, true)
   assert.is_function(mapping.callback)
   mapping.callback()
end

---@param fn fun()
---@return string[]
local function capture_notifications(fn)
   local old_notify = vim.notify
   local messages = {}
   vim.notify = function(msg, ...)
      messages[#messages + 1] = msg
   end

   local ok, err = pcall(fn)
   vim.notify = old_notify
   assert(ok, err)
   return messages
end

-- Number of `:messages` lines already accounted for, so each check only looks
-- at what appeared since the previous one.
local seen_message_lines = 0

---@return string[]
local function message_lines()
   local output = vim.api.nvim_exec2("messages", { output = true }).output or ""
   if output == "" then
      return {}
   end
   return vim.split(output, "\n", { trimempty = true })
end

-- The server reports version mismatches and other problems via
-- window/showMessage, which Neovim's default handler prints to `:messages`
-- rather than raising an error. Nothing the tests do should provoke one, so
-- treat any new line as a failure.
local function assert_no_new_messages()
   local lines = message_lines()
   local new = vim.list_slice(lines, seen_message_lines + 1, #lines)
   seen_message_lines = #lines
   assert.are.same(
      {},
      new,
      "slang-server wrote to :messages during this test (most likely a window/showMessage "
         .. "notification from the server, which Neovim prints instead of raising). New :messages lines:\n  "
         .. table.concat(new, "\n  ")
   )
end

describe("SlangServer", function()
   local capabilities = require("slang-server._lsp.capabilities")

   it("Advertises the Neovim client identity", function()
      local client = capabilities.client_info()
      assert.are.same("neovim-slang", client.name)
      assert.matches("^%d+%.%d+$", client.version)

      local version_file = io.open("../../VERSION", "r")
      if version_file then
         local server_version = version_file:read("*l")
         version_file:close()
         assert.are.same(server_version:match("^%d+%.%d+"), client.version)
      end
   end)

   -- load test SV
   vim.cmd("edit tests/foo.sv")
   vim.cmd("set filetype=systemverilog")
   local source_buf = vim.api.nvim_get_current_buf()
   local source_win = vim.api.nvim_get_current_win()
   -- start slang-server
   local server_bin = os.getenv("SLANG_SERVER_BIN") or "../../build/bin/slang-server"
   local client = vim.lsp.start({
      name = "slang-server",
      cmd = { server_bin },
      filetypes = { "systemverilog" },
      root_dir = vim.uv.cwd(),
      capabilities = capabilities.make_client_capabilities(),
   })
   assert(client)
   local function execute_server_command(command, arguments)
      local done = false
      local response
      local request_error
      vim.lsp.get_client_by_id(client):request(
         "workspace/executeCommand",
         { command = command, arguments = arguments },
         function(err, result)
            request_error = err
            response = result
            done = true
         end,
         source_buf
      )
      assert(vim.wait(5000, function()
         return done
      end))
      assert.is_nil(request_error)
      return response
   end

   local function press_key_and_wait_for_activation(win, line)
      local navigation = require("slang-server.navigation")
      local original_set_active_instance = navigation.set_active_instance
      local activated_path
      navigation.set_active_instance = function(hier_path, on_success)
         original_set_active_instance(hier_path, function()
            activated_path = hier_path
            if on_success then
               on_success()
            end
         end)
      end

      local ok, err = pcall(function()
         press_key(win, line, "<CR>")
         assert(vim.wait(5000, function()
            return activated_path ~= nil
         end))
      end)
      navigation.set_active_instance = original_set_active_instance
      assert(ok, err)
      return activated_path
   end

   local function focus_source()
      if vim.api.nvim_win_is_valid(source_win) then
         vim.api.nvim_set_current_win(source_win)
      end
      if vim.api.nvim_buf_is_valid(source_buf) then
         vim.api.nvim_set_current_buf(source_buf)
      end
   end

   -- wait for client to attach to this buffer
   local success, _ = vim.wait(5000, function()
      return #vim.lsp.get_clients() > 0
   end)
   assert(success)
   -- load the plugin, not sure if this is the canonical way to do this from busted
   vim.cmd("luafile ftplugin/systemverilog.lua")
   vim.cmd("luafile lua/slang-server/init.lua")
   -- compile design
   execute_server_command("slang.setTopLevel", { vim.api.nvim_buf_get_name(source_buf) })

   before_each(focus_source)

   after_each(function()
      local navigation = require("slang-server.navigation")
      local ok, err = pcall(function()
         if navigation.state.open then
            navigation.on_close()
         end
      end)
      focus_source()
      assert(ok, err)
   end)

   it("Merges partial navigation keymap configuration", function()
      local config = require("slang-server._core.config")
      local original = config.CONFIG

      config.update({
         navigation = {
            hierarchy = {
               keymaps = {
                  jump = "g<cr>",
                  toggle = false,
               },
            },
         },
      })

      assert.are.same("g<cr>", config.CONFIG.navigation.hierarchy.keymaps.jump)
      assert.is_false(config.CONFIG.navigation.hierarchy.keymaps.toggle)
      assert.are.same("q", config.CONFIG.navigation.hierarchy.keymaps.close)
      assert.are.same("<cr>", config.CONFIG.navigation.cells.keymaps.jump)
      assert.are.same("left", config.CONFIG.navigation.position)
      assert.are.same(50, config.CONFIG.navigation.width)
      assert.is_false(config.CONFIG.navigation.wrap)
      assert.is_true(config.CONFIG.navigation.cells.show)
      assert.are.same(25, config.CONFIG.navigation.cells.height)

      config.CONFIG = original
   end)

   it("Adds configured mappings and skips disabled mappings", function()
      local navigation = require("slang-server.navigation")
      local mappings = {}
      local spec = {
         impl = function() end,
         desc = "Test mapping",
      }

      navigation.add_mapping(mappings, "g<cr>", spec)
      navigation.add_mapping(mappings, false, spec)

      assert.are.same({ ["g<cr>"] = spec }, mappings)
   end)


   it("Routes hierarchy navigation through server commands", function()
      local lsp = require("slang-server._lsp.client")
      local capabilities = require("slang-server._lsp.capabilities")
      local original_supported = capabilities.command_supported
      local original_get_client = capabilities.get_client
      local requests = {}

      local ok, err = pcall(function()
         capabilities.command_supported = function()
            return true
         end
         capabilities.get_client = function()
            return {
               request = function(_, method, params, callback, bufnr)
                  requests[#requests + 1] = { bufnr = bufnr, method = method, params = params }
                  callback(nil, nil)
                  return true
               end,
            }
         end

         local handlers = { on_success = function() end }
         lsp.showHierLocation(7, handlers, { hierPath = "top.child", takeFocus = true })
      end)

      capabilities.command_supported = original_supported
      capabilities.get_client = original_get_client
      assert(ok, err)

      assert.are.same({
         bufnr = 7,
         method = "workspace/executeCommand",
         params = {
            command = "slang.showHierLocation",
            arguments = { { hierPath = "top.child", takeFocus = true } },
         },
      }, requests[1])
   end)

   it("Targets the same source window and buffer for hierarchy navigation", function()
      local navigation = require("slang-server.navigation")
      local lsp = require("slang-server._lsp.client")
      local capabilities = require("slang-server._lsp.capabilities")
      local original_source_win = rawget(navigation.state, "sv_win")
      local original_get_client = capabilities.get_client
      local source_win = {
         bufnr = vim.api.nvim_get_current_buf(),
         winid = vim.api.nvim_get_current_win(),
         winnr = vim.api.nvim_get_current_win(),
      }
      navigation.state.sv_win = source_win

      local original_show = lsp.showHierLocation
      local request
      local ok, err = pcall(function()
         capabilities.get_client = function(bufnr)
            if bufnr == source_win.bufnr then
               return {}
            end
         end
         lsp.showHierLocation = function(bufnr, _, params)
            request = {
               bufnr = bufnr,
               current_win = vim.api.nvim_get_current_win(),
               params = params,
            }
         end

         navigation.show_hier_location("top.child")
      end)
      lsp.showHierLocation = original_show
      capabilities.get_client = original_get_client
      navigation.state.sv_win = original_source_win

      assert(ok, err)
      assert.are.same(source_win.bufnr, request.bufnr)
      assert.are.same(source_win.winid, request.current_win)
      assert.are.same({ hierPath = "top.child", takeFocus = true }, request.params)
   end)

   it("Does not request hierarchy navigation without a valid source window", function()
      local navigation = require("slang-server.navigation")
      local lsp = require("slang-server._lsp.client")
      local original_source_win = rawget(navigation.state, "sv_win")
      local original_show = lsp.showHierLocation
      local requested = false

      navigation.state.sv_win = false
      lsp.showHierLocation = function()
         requested = true
      end
      local messages = capture_notifications(function()
         navigation.show_hier_location("top.child")
      end)
      lsp.showHierLocation = original_show
      navigation.state.sv_win = original_source_win

      assert.is_false(requested)
      assert.are.same({ "Cannot jump to location: invalid target window" }, messages)
   end)

   it("Generic quick pick dispatches its selected value", function()
      local client_commands = require("slang-server._lsp.clientCommands")
      local original_select = vim.ui.select
      local original_execute = client_commands.executeServerCommand
      local command
      local selected

      local ok, err = pcall(function()
         client_commands.executeServerCommand = function(selected_command, value)
            command = selected_command
            selected = value
         end
         vim.ui.select = function(items, options, on_choice)
            assert.are.same("Pick one", options.prompt)
            assert.are.same("slang.quickPick", options.kind)
            assert.are.same("second (current)", options.format_item(items[2]))
            on_choice(items[2])
         end
         vim.lsp.commands["slang.quickPick"]({
            title = "Pick an item",
            command = "slang.quickPick",
            arguments = {
               {
                  placeholder = "Pick one",
                  items = {
                     { label = "first", value = 1 },
                     { label = "second", description = "(current)", value = 2 },
                  },
                  onSelectCommand = "test.callback",
               },
            },
         }, { bufnr = 0 })
      end)
      vim.ui.select = original_select
      client_commands.executeServerCommand = original_execute

      assert(ok, err)
      assert.are.same("test.callback", command)
      assert.are.same(2, selected)
   end)

   it("Reports when a quick-pick command cannot be sent", function()
      local client_commands = require("slang-server._lsp.clientCommands")
      local original_get_client = vim.lsp.get_client_by_id

      local messages = capture_notifications(function()
         vim.lsp.get_client_by_id = function()
            return {
               request = function()
                  return false
               end,
            }
         end
         client_commands.executeServerCommand("slang.activateInstance", {}, {
            bufnr = 0,
            client_id = 42,
         })
      end)

      vim.lsp.get_client_by_id = original_get_client
      assert.are.same({ "slang-server: failed to send workspace/executeCommand request" }, messages)
   end)

   it("Discards hierarchy reveal results from an older session", function()
      local hierarchy = require("slang-server.navigation.hierarchy")
      local navigation = require("slang-server.navigation")
      local lsp = require("slang-server._lsp.client")
      local original_tree = hierarchy.state.tree
      local original_split = hierarchy.state.split
      local original_generation = hierarchy.state.generation
      local original_open_state = navigation.state.open
      local original_source_buf = rawget(navigation.state, "sv_buf")
      local original_get_scopes = lsp.getScopes
      local deferred
      local old_tree = {
         get_nodes = function()
            return { {} }
         end,
         render = function() end,
      }

      local ok, err = pcall(function()
         hierarchy.state.tree = old_tree
         hierarchy.state.split = { winid = vim.api.nvim_get_current_win() }
         hierarchy.state.generation = 20
         navigation.state.open = true
         navigation.state.sv_buf = { bufnr = 7 }
         lsp.getScopes = function(_, handlers)
            deferred = handlers.on_success
         end

         hierarchy.reveal("top", { focus = true })
         hierarchy.state.generation = 21
         deferred({ { path = "", children = {} } })
      end)

      hierarchy.state.tree = original_tree
      hierarchy.state.split = original_split
      hierarchy.state.generation = original_generation
      navigation.state.open = original_open_state
      navigation.state.sv_buf = original_source_buf
      lsp.getScopes = original_get_scopes

      assert(ok, err)
   end)

   it("Discards older reveal results in the same hierarchy session", function()
      local hierarchy = require("slang-server.navigation.hierarchy")
      local navigation = require("slang-server.navigation")
      local lsp = require("slang-server._lsp.client")
      local original_tree = hierarchy.state.tree
      local original_split = hierarchy.state.split
      local original_generation = hierarchy.state.generation
      local original_open_state = navigation.state.open
      local original_source_buf = rawget(navigation.state, "sv_buf")
      local original_get_scopes = lsp.getScopes
      local responses = {}
      local nodes = { { _uid = "__message" } }
      local mutations = 0
      local tree = {
         get_nodes = function()
            return nodes
         end,
         get_node = function() end,
         set_nodes = function(_, refreshed)
            nodes = refreshed
            mutations = mutations + 1
         end,
         render = function() end,
      }

      local ok, err = pcall(function()
         hierarchy.state.tree = tree
         hierarchy.state.split = { winid = vim.api.nvim_get_current_win() }
         hierarchy.state.generation = 20
         navigation.state.open = true
         navigation.state.sv_buf = { bufnr = 7 }
         lsp.getScopes = function(_, handlers)
            responses[#responses + 1] = handlers
         end

         hierarchy.reveal("old")
         hierarchy.reveal("new")
         responses[2].on_success({
            { path = "", children = { { instName = "new", kind = "Instance", children = {} } } },
         })
         responses[1].on_success({
            { path = "", children = { { instName = "old", kind = "Instance", children = {} } } },
         })

         assert.are.same(1, mutations)
         assert.are.same("new", nodes[1].instName)
      end)

      hierarchy.state.tree = original_tree
      hierarchy.state.split = original_split
      hierarchy.state.generation = original_generation
      navigation.state.open = original_open_state
      navigation.state.sv_buf = original_source_buf
      lsp.getScopes = original_get_scopes

      assert(ok, err)
   end)

   it("Reveals paths without reopening an active hierarchy", function()
      local hierarchy = require("slang-server.navigation.hierarchy")
      local navigation = require("slang-server.navigation")
      local original_reveal = hierarchy.reveal
      local original_show = hierarchy.show
      local original_state = navigation.state.open
      local revealed
      local reopened = false

      local ok, err = pcall(function()
         hierarchy.reveal = function(path, opts)
            revealed = { path, opts }
         end
         hierarchy.show = function()
            reopened = true
         end
         navigation.state.open = true

         navigation.show("top.child", true)

         assert.are.same({ "top.child", { focus = true } }, revealed)
         assert.is_false(reopened)
      end)

      hierarchy.reveal = original_reveal
      hierarchy.show = original_show
      navigation.state.open = original_state

      assert(ok, err)
   end)

   it("Active instance notifications reveal an open hierarchy", function()
      local client_commands = require("slang-server._lsp.clientCommands")
      local client_state = require("slang-server._lsp.state")
      local navigation = require("slang-server.navigation")
      local hierarchy = require("slang-server.navigation.hierarchy")
      local original_reveal = hierarchy.reveal
      local original_state = navigation.state.open
      local original_get_client = vim.lsp.get_client_by_id
      local original_refresh = vim.lsp.codelens.refresh
      local client_id = 12345
      local original_client_state = client_state.clients[client_id]
      local bufnr = vim.api.nvim_get_current_buf()
      local refreshes = {}
      local revealed

      local ok, err = pcall(function()
         client_state.clients[client_id] = nil
         hierarchy.reveal = function(path, opts)
            revealed = { path, opts }
         end
         vim.lsp.get_client_by_id = function(id)
            assert.are.same(client_id, id)
            return {
               attached_buffers = { [bufnr] = true },
               supports_method = function(_, method, method_bufnr)
                  assert.are.same(vim.lsp.protocol.Methods.textDocument_codeLens, method)
                  assert.are.same(bufnr, method_bufnr)
                  return true
               end,
            }
         end
         vim.lsp.codelens.refresh = function(opts)
            refreshes[#refreshes + 1] = opts.bufnr
         end

         navigation.state.open = false
         client_commands.activeInstanceChanged(
            nil,
            { hierPath = "top.hidden", interactionSource = "codeLensSelect" },
            { client_id = client_id }
         )
         assert.is_nil(revealed)

         navigation.state.open = true
         client_commands.activeInstanceChanged(
            nil,
            { hierPath = "top.visible", interactionSource = "codeLensSelect" },
            { client_id = client_id }
         )
         assert.are.same({ "top.visible", { select = true } }, revealed)
         assert.are.same({ active_path = "top.visible" }, client_state.clients[client_id])
         assert.are.same({ bufnr, bufnr }, refreshes)
      end)
      hierarchy.reveal = original_reveal
      navigation.state.open = original_state
      vim.lsp.get_client_by_id = original_get_client
      vim.lsp.codelens.refresh = original_refresh
      client_state.clients[client_id] = original_client_state

      assert(ok, err)
   end)

   it("Single-instance code lenses reveal an open hierarchy", function()
      local client_commands = require("slang-server._lsp.clientCommands")
      local original_reveal = client_commands.revealInHierarchy
      local shown

      local ok, err = pcall(function()
         client_commands.revealInHierarchy = function(params)
            shown = params
         end
         vim.lsp.commands["slang.showInHierarchy"]({
            arguments = { { hierPath = "top.only" } },
         })
      end)
      client_commands.revealInHierarchy = original_reveal

      assert(ok, err)
      assert.are.same({ hierPath = "top.only" }, shown)
   end)

   it("Parses and resolves hierarchy path segments", function()
      local path = require("slang-server.navigation.path")
      assert.are.same(
         { "pkg", "top", "gen", "[2]", "child" },
         path.split("pkg::top.gen[2].child")
      )
      assert.are.same("pkg::member", path.join("pkg", "member", "Package"))
      assert.are.same("top.array[2]", path.join("top.array", "[2]", "InstanceArray"))
      assert.are.same("top.child", path.join("top", "child", "Instance"))

      local combined = { { instName = "gen[2]", path = "top.gen[2]" } }
      local child, index = path.resolve_child(combined, { "gen", "[2]" }, 1)
      assert.are.same(combined[1], child)
      assert.are.same(2, index)

      local separate = { { instName = "[2]", path = "top.gen[2]" } }
      child, index = path.resolve_child(separate, { "[2]" }, 1, "top.gen")
      assert.are.same(separate[1], child)
      assert.are.same(1, index)
   end)

   -- Catches anything the server complained about, including messages emitted
   -- during startup, which land before the first test runs.
   after_each(assert_no_new_messages)

   it("Hierarchy no args", function()
      vim.cmd("SlangServer hierarchy")
      local lines = wait_on("Slang-server: Hierarchy")
      local hierarchy = require("slang-server.navigation.hierarchy")
      local cells = require("slang-server.navigation.cells")
      assert.is_false(vim.api.nvim_get_option_value("wrap", { win = hierarchy.state.split.winid }))
      assert.is_false(vim.api.nvim_get_option_value("wrap", { win = cells.state.split.winid }))
      local expected = [=[
   foo foo]=]
      assert.are.same(expected, table.concat(lines, "\n"))
      lines = wait_on("Slang-server: Cells")
      expected = [=[
  foo (1)
   └╴foo
  sub (4)]=]
      assert.are.same(expected, table.concat(lines, "\n"))

      local source_winid = require("slang-server.navigation").state.source_winid
      local source_bufnr = vim.api.nvim_win_get_buf(source_winid)
      for _, state in ipairs({ hierarchy.state, cells.state }) do
         local target_bufnr = vim.api.nvim_create_buf(true, false)
         vim.api.nvim_set_current_win(state.split.winid)
         vim.api.nvim_win_set_buf(state.split.winid, target_bufnr)

         assert.are.same(state.split.bufnr, vim.api.nvim_win_get_buf(state.split.winid))
         assert.are.same(target_bufnr, vim.api.nvim_win_get_buf(source_winid))

         vim.api.nvim_win_set_buf(source_winid, source_bufnr)
         vim.api.nvim_buf_delete(target_bufnr, { force = true })
      end
      vim.api.nvim_buf_delete(0, { force = true })
   end)

   it("Focuses an existing hierarchy window", function()
      local navigation = require("slang-server.navigation")
      local hierarchy = package.loaded["slang-server.navigation/hierarchy"]
         or package.loaded["slang-server.navigation.hierarchy"]
         or require("slang-server.navigation.hierarchy")
      local original_open = navigation.state.open
      local original_split = hierarchy.state.split
      local original_reveal = hierarchy.reveal
      local original_is_valid = vim.api.nvim_win_is_valid
      local original_set_current = vim.api.nvim_set_current_win
      local focused

      local ok, err = pcall(function()
         navigation.state.open = true
         hierarchy.state.split = { winid = 42 }
         hierarchy.reveal = function() end
         vim.api.nvim_win_is_valid = function(winid)
            return winid == 42
         end
         vim.api.nvim_set_current_win = function(winid)
            focused = winid
         end

         navigation.show("")
         assert.are.same(42, focused)
      end)
      navigation.state.open = original_open
      hierarchy.state.split = original_split
      hierarchy.reveal = original_reveal
      vim.api.nvim_win_is_valid = original_is_valid
      vim.api.nvim_set_current_win = original_set_current
      assert(ok, err)
   end)

   local function with_hierarchy_replies(test)
      local hierarchy = require("slang-server.navigation.hierarchy")
      local lsp = require("slang-server._lsp.client")
      local original_scopes, original_scope = lsp.getScopes, lsp.getScope
      local nui_tree = require("slang-server._core.ui").NuiTree
      local original_node = nui_tree.Node
      local function instance(name)
         return { kind = "Instance", instName = name, declName = name, children = {} }
      end
      local a, b = instance("a"), instance("b")
      local members = { { kind = "Param", instName = "width", type = "int", value = "1" } }
      local other = instance("other")
      other.children = { { kind = "Port", instName = "clock", type = "input logic" } }
      local tree_data = { roots = { other, instance("top") }, children = { a, b }, members = members }
      local ok, err = pcall(function()
         lsp.getScopes = function(_, handlers, params)
            handlers.on_success({
               { path = "", children = tree_data.roots },
               { path = "top", children = tree_data.children },
               { path = params.hierPath == "top.b" and "top.b" or "top.a", children = tree_data.members },
            })
         end
         vim.cmd("SlangServer hierarchy top.a")
         local tree = hierarchy.state.tree
         local calls = { replace = 0, render = 0 }
         local set_nodes, render = tree.set_nodes, tree.render
         tree.set_nodes = function(self, ...)
            calls.replace = calls.replace + 1
            return set_nodes(self, ...)
         end
         tree.render = function(self, ...)
            calls.render = calls.render + 1
            return render(self, ...)
         end
         local function selected_id()
            local row = vim.api.nvim_win_get_cursor(hierarchy.state.split.winid)[1]
            return tree:get_node(row):get_id()
         end
         test(hierarchy, tree, calls, selected_id, function()
            tree_data.children = { b, a, instance("c") }
         end, tree_data, function()
            local count = 0
            nui_tree.Node = function(...)
               count = count + 1
               return original_node(...)
            end
            return function() return count end
         end)
      end)
      nui_tree.Node = original_node
      lsp.getScopes, lsp.getScope = original_scopes, original_scope
      assert(ok, err)
   end

   it("Reuses nodes and rendered rows on repeated hierarchy reveals", function()
      with_hierarchy_replies(function(hierarchy, tree, calls, selected_id, _, data)
         local a = tree:get_node("top.a")
         assert.are.same("top.a", selected_id())

         data.members[1].value = "2"
         hierarchy.reveal("top.a.width", { select = true })
         assert.are.same("top.a.width", selected_id())
         assert.are.same("2", tree:get_node("top.a.width").value)
         assert.is_true(a == tree:get_node("top.a"))
         assert.are.same({ replace = 0, render = 0 }, calls)

         assert.is_true(a:collapse())
         tree:render()
         calls.render = 0
         hierarchy.reveal("top.a", { select = true })
         assert.are.same("top.a", selected_id())
         assert.is_true(a:is_expanded())
         assert.are.same({ replace = 0, render = 1 }, calls)
      end)
   end)

   it("Rebuilds once for changed children and keeps the expanded sibling", function()
      with_hierarchy_replies(function(hierarchy, tree, calls, selected_id, change_children, data, count_nodes)
         for i = 1, 64 do
            data.roots[1].children[i + 1] = { kind = "Logic", instName = "signal" .. i, type = "logic" }
         end
         hierarchy.reveal("top.a", { select = true })
         calls.replace, calls.render = 0, 0
         local other = tree:get_node("other")
         local clock = tree:get_node("other.clock")
         local nodes_created = count_nodes()
         assert.is_false(other:is_expanded())
         change_children()
         hierarchy.reveal("top.b", { select = true })
         assert.are.same("top.b", selected_id())
         assert.is_true(tree:get_node("top.a"):is_expanded())
         assert.is_not_nil(tree:get_node("top.a.width"))
         assert.is_true(other == tree:get_node("other"))
         assert.is_true(clock == tree:get_node("other.clock"))
         assert.are.same({ "b", "a", "c" }, vim.tbl_map(function(node)
            return node.instName
         end, tree:get_nodes("top")))
         assert.are.same({ replace = 1, render = 1 }, calls)
         assert.are.same(5, nodes_created())
      end)
   end)

   it("Refreshes labels in place without replacing nodes", function()
      with_hierarchy_replies(function(hierarchy, tree, calls, selected_id, _, data, count_nodes)
         local width = tree:get_node("top.a.width")
         local nodes_created = count_nodes()
         data.members[1].type = "longint"
         hierarchy.reveal("top.a.width", { select = true })
         local node, row = tree:get_node("top.a.width")
         assert.is_true(width == node)
         assert.are.same("top.a.width", selected_id())
         local line = vim.api.nvim_buf_get_lines(tree.bufnr, row - 1, row, false)[1]
         assert.is_not_nil(line:find("width longint", 1, true))
         assert.are.same({ replace = 0, render = 1 }, calls)
         assert.are.same(0, nodes_created())
      end)
   end)

   it("Clears authoritative empty children but preserves a lazy instance's cache", function()
      with_hierarchy_replies(function(hierarchy, tree, calls, selected_id, _, data)
         data.roots[1].children = {}
         hierarchy.reveal("top.b", { select = true })
         assert.are.same("top.b", selected_id())
         assert.is_nil(tree:get_node("other.clock"))
         assert.is_not_nil(tree:get_node("top.a.width"))
         assert.is_true(tree:get_node("top.a"):is_expanded())

         data.members = {}
         hierarchy.reveal("top.b", { select = true })
         assert.is_nil(tree:get_node("top.b.width"))
         assert.is_true(tree:get_node("top.b")._populated)
      end)
   end)

   it("Preserves surviving array indices when the displayed bounds change", function()
      with_hierarchy_replies(function(hierarchy, tree, calls, selected_id, _, data)
         local index = { kind = "Instance", instName = "[0]", declName = "child", children = {
            { kind = "Param", instName = "width", type = "int", value = "1" },
         } }
         local removed = { kind = "Instance", instName = "[1]", declName = "child", children = {} }
         local array = { kind = "InstanceArray", instName = "arr", declName = "child[0:1]", children = { index, removed } }
         data.children[3] = array
         hierarchy.reveal("top.a", { select = true })
         local old_array = tree:get_node("top.arr")
         old_array:expand()
         tree:get_node("top.arr[0]"):expand()
         tree:render()

         -- The next reply contains a lazy placeholder for index zero.
         index.children = {}
         array.declName, array.children = "child[0:0]", { index }
         hierarchy.reveal("top.a", { select = true })
         assert.is_true(old_array == tree:get_node("top.arr"))
         assert.is_true(tree:get_node("top.arr[0]"):is_expanded())
         assert.is_not_nil(tree:get_node("top.arr[0].width"))
         assert.is_nil(tree:get_node("top.arr[1]"))
         local _, row = tree:get_node("top.arr")
         local line = vim.api.nvim_buf_get_lines(tree.bufnr, row - 1, row, false)[1]
         assert.is_not_nil(line:find("child[0:0]", 1, true))
      end)
   end)

   it("Rejects duplicate paths without changing the live hierarchy", function()
      with_hierarchy_replies(function(hierarchy, tree, calls, selected_id, _, data)
         local top = tree:get_node("top")
         data.members[1].get_id = "ignored wire field"
         hierarchy.reveal("top.a")
         assert.are.same("top.a.width", tree:get_node("top.a.width"):get_id())
         data.members[2] = data.members[1]
         local messages = capture_notifications(function()
            hierarchy.reveal("top.a")
         end)
         assert.are.same(1, #messages)
         assert.is_not_nil(messages[1]:find("duplicate hierarchy path: top.a.width", 1, true))
         assert.is_true(top == tree:get_node("top"))
         assert.are.same("top.a", selected_id())
         assert.are.same({ replace = 0, render = 0 }, calls)
      end)
   end)

   it("Applies a pending expansion to the live node after a hierarchy rebuild", function()
      with_hierarchy_replies(function(hierarchy, tree, _, _, change_children)
         local lsp = require("slang-server._lsp.client")
         local complete
         lsp.getScope = function(_, handlers)
            complete = handlers.on_success
         end

         local win = hierarchy.state.split.winid
         local old, row = tree:get_node("top.b")
         press_key(win, row, "<Space>")
         assert.is_function(complete)

         change_children()
         hierarchy.reveal("top.a", { select = true })
         local current = tree:get_node("top.b")
         assert.is_true(current ~= old)
         complete({ { kind = "Param", instName = "loaded", type = "int", value = "1" } })
         assert.is_true(current:is_expanded())
         assert.is_not_nil(tree:get_node("top.b.loaded"))
      end)
   end)

   it("Keeps a branch collapsed when a pending load completes", function()
      with_hierarchy_replies(function(hierarchy, tree)
         local lsp = require("slang-server._lsp.client")
         local complete
         lsp.getScope = function(_, handlers)
            complete = handlers.on_success
         end

         local win = hierarchy.state.split.winid
         local b, row = tree:get_node("top.b")
         press_key(win, row, "<Space>")
         press_key(win, row, "<Space>")
         complete({ { kind = "Param", instName = "loaded", type = "int", value = "1" } })
         assert.is_false(b:is_expanded())
         local child, child_row = tree:get_node("top.b.loaded")
         assert.is_not_nil(child)
         assert.is_nil(child_row)
      end)
   end)

   it("Ignores pending load callbacks after a reveal supplies the scope", function()
      with_hierarchy_replies(function(hierarchy, tree)
         local lsp = require("slang-server._lsp.client")
         local request
         lsp.getScope = function(_, handlers)
            request = handlers
         end

         local win = hierarchy.state.split.winid
         local _, row = tree:get_node("top.b")
         press_key(win, row, "<Space>")
         hierarchy.reveal("top.b", { select = true })
         local messages = capture_notifications(function()
            request.on_failure("stale failure")
            request.on_success({ { kind = "Param", instName = "stale", type = "int", value = "1" } })
         end)
         assert.are.same({}, messages)
         assert.is_nil(tree:get_node("top.b.stale"))
         assert.is_not_nil(tree:get_node("top.b.width"))
      end)
   end)

   it("Explicit commands use the source buffer when focus is in the hierarchy panel", function()
      vim.cmd("SlangServer hierarchy")
      wait_on("Slang-server: Hierarchy")

      local messages = capture_notifications(function()
         vim.cmd("SlangServer setTopLevel " .. vim.fn.fnameescape(vim.fn.fnamemodify("tests/foo.sv", ":p")))
      end)
      for _, msg in ipairs(messages) do
         assert.is_nil(string.find(msg, "no slang-server LSP client attached", 1, true))
      end

      vim.api.nvim_buf_delete(0, { force = true })
   end)

   it("Context-sensitive commands require source buffer focus", function()
      vim.cmd("SlangServer hierarchy")
      wait_on("Slang-server: Hierarchy")

      local messages = capture_notifications(function()
         vim.cmd("SlangServer setTopLevel")
         vim.cmd("SlangServer addToWaves")
      end)

      assert.are.same({
         "slang-server: 'setTopLevel' requires a buffer with an attached slang-server LSP client.",
         "slang-server: 'addToWaves' requires a buffer with an attached slang-server LSP client.",
      }, messages)

      for _, msg in ipairs(messages) do
         assert.is_nil(string.find(msg, "Please upgrade slang-server", 1, true))
      end

      vim.api.nvim_buf_delete(0, { force = true })
   end)

   it("Hierarchy with scope arg", function()
      vim.cmd("SlangServer hierarchy foo.gen_loop[2].the_sub")
      local lines = wait_on("Slang-server: Hierarchy")
      local expected = [=[
   foo foo
   └╴ 󰅩 gen_loop
     ├╴ 󰅩 [0]
     ├╴ 󰅩 [1]
     ├╴ 󰅩 [2]
       ├╴   i integer
       └╴  the_sub sub
         └╴   param int
     └╴ 󰅩 [3]]=]
      assert.are.same(expected, table.concat(lines, "\n"))
      lines = wait_on("Slang-server: Cells")
      expected = [=[
  foo (1)
   └╴foo
  sub (4)]=]
      assert.are.same(expected, table.concat(lines, "\n"))
      vim.api.nvim_buf_delete(0, { force = true })
   end)

   it("Hierarchy renders interface ports and tolerates missing decorations", function()
      local request_buf = vim.api.nvim_get_current_buf()
      local function set_top_level(path)
         local response, request_error = vim.lsp.get_client_by_id(client):request_sync(
            "workspace/executeCommand",
            {
               command = "slang.setTopLevel",
               arguments = { vim.fn.fnamemodify(path, ":p") },
            },
            5000,
            request_buf
         )
         assert(response, request_error)
         assert.is_nil(response.err)
      end

      set_top_level("tests/interface_ports.sv")
      vim.cmd("SlangServer hierarchy interface_top.u")
      local lines = wait_on("Slang-server: Hierarchy")
      find_line(lines, "single_bus")
      find_line(lines, "bus_array")
      vim.api.nvim_buf_delete(0, { force = true })

      local config = require("slang-server._core.config").CONFIG
      local interfaceport = config.kinds.interfaceport
      config.kinds.interfaceport = nil
      local ok, err = pcall(function()
         vim.cmd("SlangServer hierarchy interface_top.u")
         lines = wait_on("Slang-server: Hierarchy")
         find_line(lines, "? single_bus")
         vim.api.nvim_buf_delete(0, { force = true })
      end)
      config.kinds.interfaceport = interfaceport
      set_top_level("tests/foo.sv")
      assert(ok, err)
   end)

   it("Cell selections activate instances", function()
      execute_server_command("slang.setTopLevel", { vim.api.nvim_buf_get_name(source_buf) })
      vim.cmd("SlangServer hierarchy")

      local lines, cells_win = wait_on("Slang-server: Cells")
      press_key(cells_win, find_line(lines, "sub (4)"), "<Space>")
      lines, cells_win = wait_on("Slang-server: Cells")
      local target = "foo.gen_loop[2].the_sub"
      local activated = press_key_and_wait_for_activation(cells_win, find_line(lines, target))
      assert.are.same(target, activated)

      local active = execute_server_command("slang.getActiveInstance", { "sub" })
      assert.are.same(target, active.instPath)

      local _, hierarchy_win = wait_on("Slang-server: Hierarchy")
      vim.api.nvim_set_current_win(hierarchy_win)
      vim.api.nvim_buf_delete(0, { force = true })
   end)

   it("Hierarchy selections activate instances", function()
      execute_server_command("slang.setTopLevel", { vim.api.nvim_buf_get_name(source_buf) })
      local target = "foo.gen_loop[3].the_sub"
      vim.cmd("SlangServer hierarchy " .. target)

      local lines, hierarchy_win = wait_on("Slang-server: Hierarchy")
      local activated = press_key_and_wait_for_activation(
         hierarchy_win,
         find_line(lines, "the_sub sub")
      )
      assert.are.same(target, activated)

      local active = execute_server_command("slang.getActiveInstance", { "sub" })
      assert.are.same(target, active.instPath)
      vim.api.nvim_set_current_win(hierarchy_win)
      vim.api.nvim_buf_delete(0, { force = true })
   end)

   it("Renders and expands interface ports", function()
      local ok, err = pcall(function()
         local interface_file = vim.fn.fnamemodify("tests/interface_port_arrays.sv", ":p")
         vim.cmd("SlangServer setTopLevel " .. vim.fn.fnameescape(interface_file))
         vim.cmd("SlangServer hierarchy interface_port_top.dut.bus.valid")

         local lines = wait_on("Slang-server: Hierarchy")
         local rendered = table.concat(lines, "\n")
         assert.is_not_nil(string.find(rendered, "󰈀 bus test_bus", 1, true))
         assert.is_not_nil(string.find(rendered, "valid logic", 1, true))

         require("slang-server.navigation").on_close()
         vim.cmd("SlangServer hierarchy interface_port_top.dut.buses[-1].valid")
         lines = wait_on("Slang-server: Hierarchy")
         rendered = table.concat(lines, "\n")
         assert.is_not_nil(string.find(rendered, "󰈀 buses test_bus", 1, true))
         assert.is_not_nil(string.find(rendered, "󰈀 [-1] test_bus", 1, true))
         assert.is_not_nil(string.find(rendered, "valid logic", 1, true))
      end)

      local navigation = require("slang-server.navigation")
      if navigation.state.open then
         navigation.on_close()
      end
      local foo_file = vim.fn.fnamemodify("tests/foo.sv", ":p")
      vim.cmd("SlangServer setTopLevel " .. vim.fn.fnameescape(foo_file))
      assert(ok, err)
   end)
end)

-- TODO (tests)
-- * cone tracing
-- * WCP
