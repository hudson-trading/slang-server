local config = require("slang-server._core.config").CONFIG
local ui = require("slang-server._core.ui")
local hl = require("slang-server._core.highlights")
local client = require("slang-server._lsp.client")
local handlers = require("slang-server.handlers")
local util = require("slang-server.util")
local hierarchy_path = require("slang-server.navigation.path")

local M = {}
local reveal_generation = 0

local expandable_kinds = {
   Instance = true,
   Scope = true,
   InstanceArray = true,
   ScopeArray = true,
   InterfacePort = true,
   InterfacePortArray = true,
   Package = true,
}

---@type slang-server.navigation.hierarchy.State
M.state = { generation = 0 }

function M.on_close()
   require("slang-server.navigation").unprotect_window(M.state)
   M.state.generation = M.state.generation + 1
   vim.api.nvim_buf_delete(M.state.split.bufnr, { force = true })
   M.state.tree = nil
   M.state.split = nil
end

---@param node slang-server.navigation.HierNode
---@param parent_node slang-server.navigation.TreeNode?
local function prepare_node(node, parent_node)
   local navigation = require("slang-server.navigation")
   local line = ui.NuiLine()

   if node.text then
      navigation.make_comment_line(node, line)
   else
      local decoration = config.kinds[string.lower(node.kind)] or { icon = "?", hl = hl.HIER_NORMAL }
      local expander = " "

      if expandable_kinds[node.kind] then
         if node._expandable and not node:is_expanded() then
            expander = ""
         else
            expander = ""
         end
      elseif node.kind == "Port" then
         if (node.type or ""):find("^input") then
            decoration = decoration.input
         elseif (node.type or ""):find("^output") then
            decoration = decoration.output
         else
            decoration = decoration.inout
         end
      end

      local box = " "
      if parent_node then
         -- Looking up a row while NUI is rendering can cache an incomplete layout.
         local ids = parent_node:get_child_ids()
         if #ids > 0 then
            box = node:get_id() == ids[#ids] and " └╴" or " ├╴"
         end
      end

      local hint
      if (node.kind == "Instance" or node.kind == "InstanceArray") and node.declName and node.declName ~= "" then
         hint = node.declName
      elseif node.type and node.type ~= "" then
         hint = node.type
      end

      line:append(string.rep("  ", node:get_depth() - 1) .. box, hl.HIER_SUBTLE)
      line:append(expander, hl.HIER_NORMAL)
      line:append(" " .. decoration.icon, decoration.hl)
      line:append(" " .. node.instName, decoration.hl)
      if hint then
         line:append(" " .. hint, hl.HIER_SUBTLE)
      end
   end

   return line
end

---@class slang-server.navigation.HierarchyEntry
---@field path string
---@field kind slang-server.SlangKind
---@field instName string
---@field wire slang-server.lsp.Node

---@class slang-server.navigation.HierarchyEdit
---@field node slang-server.navigation.TreeNode
---@field wire slang-server.lsp.Node
---@field supplied boolean
---@field expand boolean

---@class slang-server.navigation.HierarchyPlan
---@field tree NuiTree
---@field scopes table<string, slang-server.navigation.HierarchyEntry[]>
---@field expand boolean
---@field visited table<string, boolean>
---@field replacements { parent: string?, nodes: NuiTree.Node[] }[]
---@field updates slang-server.navigation.HierarchyEdit[]

---@param children slang-server.lsp.Node[]
---@param parent { path: string, kind: slang-server.SlangKind }?
---@return slang-server.navigation.HierarchyEntry[]
local function read_children(children, parent)
   if not vim.islist(children) then
      error("expected a list of hierarchy entries", 0)
   end
   local entries = {}
   local parent_path = parent and parent.path or ""
   local parent_kind = parent and parent.kind
   for i, entry in ipairs(children) do
      if type(entry) ~= "table" or type(entry.instName) ~= "string" or entry.instName == "" then
         error("invalid hierarchy name", 0)
      end
      if type(entry.kind) ~= "string" then
         error("invalid hierarchy kind", 0)
      end
      entries[i] = {
         instName = entry.instName,
         path = hierarchy_path.join(parent_path, entry.instName, parent_kind),
         kind = entry.kind,
         wire = entry,
      }
   end
   return entries
end

---@param node { kind: slang-server.SlangKind, declName: string? }
---@return string?
local function declaration_identity(node)
   local name = node.declName
   if node.kind == "InstanceArray" and name then
      -- The server appends the current bounds to the array's display label.
      return name:match("^(.*)%[[^%[%]]+%]$") or name
   end
   return name
end

---@param old slang-server.navigation.HierNode
---@param entry slang-server.navigation.HierarchyEntry
---@return boolean
local function matches_node_identity(old, entry)
   if old._uid ~= entry.path then
      return false
   end
   ---@cast old slang-server.navigation.TreeNode
   return old.kind == entry.kind and declaration_identity(old) == declaration_identity(entry.wire)
end

---@param entry slang-server.navigation.HierarchyEntry
---@param nested boolean
---@return slang-server.navigation.HierarchyEntry[]?
local function inline_children(entry, nested)
   local children = entry.wire.children
   if children == nil then
      return nil
   end
   -- Root instances are filled. Empty lists on packages and nested instances
   -- can be lazy placeholders; scope and array lists are authoritative.
   if type(children) == "table" and next(children) == nil
      and (entry.kind == "Package" or (entry.kind == "Instance" and nested))
   then
      return nil
   end
   return read_children(children, entry)
end

---@param old slang-server.navigation.HierNode[]
---@param entries slang-server.navigation.HierarchyEntry[]
---@return boolean
local function can_reuse_child_list(old, entries)
   if #old ~= #entries then
      return false
   end
   for i, entry in ipairs(entries) do
      if not matches_node_identity(old[i], entry) then
         return false
      end
   end
   return true
end

---@param plan slang-server.navigation.HierarchyPlan
---@param id string
---@param parent string?
---@param replace boolean
local function check_path(plan, id, parent, replace)
   if plan.visited[id] then
      error("duplicate hierarchy path: " .. id, 0)
   end
   plan.visited[id] = true
   if replace then
      local live = plan.tree:get_node(id)
      if live and live:get_parent_id() ~= parent then
         error("conflicting hierarchy path: " .. id, 0)
      end
   end
end

---@param node slang-server.navigation.TreeNode
---@param wire slang-server.lsp.Node
local function copy_metadata(node, wire)
   node.instLoc = wire.instLoc
   node.declLoc = wire.declLoc
   node.type = wire.type
   node.declName = wire.declName
   node.value = wire.value
   node._expandable = wire.children ~= nil
end

---@param id string
---@param entry slang-server.navigation.HierarchyEntry?
---@param previous slang-server.navigation.HierNode?
---@param children NuiTree.Node[]
---@param supplied boolean
---@param expand boolean
---@return NuiTree.Node
local function new_node(id, entry, previous, children, supplied, expand)
   if not entry and previous and not previous.path then
      ---@cast previous slang-server.navigation.MessageNode
      return ui.NuiTree.Node({ _uid = id, text = previous.text })
   end
   ---@cast previous slang-server.navigation.TreeNode?
   local wire = entry and entry.wire or previous
   ---@cast wire slang-server.lsp.Node
   local data = {
      _uid = id,
      path = id,
      kind = wire.kind,
      instName = wire.instName,
      _populated = supplied or (previous and previous._populated) or false,
      _scope_request = not supplied and previous and previous._scope_request or nil,
   }
   ---@cast data slang-server.navigation.TreeNode
   copy_metadata(data, wire)
   if not entry and previous then
      data._expandable = previous._expandable
   end
   local node = ui.NuiTree.Node(data, children)
   if expand or (previous and previous:is_expanded()) then
      node:expand()
   end
   return node
end

---@param plan slang-server.navigation.HierarchyPlan
---@param parent_id string?
---@param has_old boolean
---@param entries slang-server.navigation.HierarchyEntry[]?
---@param clone boolean
---@return NuiTree.Node[]
local function reconcile(plan, parent_id, has_old, entries, clone)
   ---@type slang-server.navigation.HierNode[]
   local old = has_old and plan.tree:get_nodes(parent_id) or {}
   local replace = clone or (entries ~= nil and not can_reuse_child_list(old, entries))
   local by_id, nodes = {}, {}
   if replace and entries then
      for _, node in ipairs(old) do
         by_id[node._uid] = node
      end
   end
   for i = 1, #(entries or old) do
      local entry = entries and entries[i]
      local id = entry and entry.path or old[i]._uid
      check_path(plan, id, parent_id, replace)
      ---@type slang-server.navigation.HierNode?
      local previous = old[i]
      if replace and entry then
         previous = by_id[id]
         if previous and not matches_node_identity(previous, entry) then
            previous = nil
         end
      end
      local explicit = plan.scopes[id]
      local supplied = explicit or (entry and inline_children(entry, parent_id ~= nil))
      local expand = explicit ~= nil and plan.expand
      local children = {}
      if supplied or (replace and previous and previous.path) then
         children = reconcile(plan, id, previous ~= nil, supplied, replace)
      end
      if replace then
         nodes[i] = new_node(id, entry, previous, children, supplied ~= nil, expand)
      elseif entry then
         ---@cast previous slang-server.navigation.TreeNode
         plan.updates[#plan.updates + 1] = { node = previous, wire = entry.wire, supplied = supplied ~= nil, expand = expand }
      end
   end
   if replace and not clone then
      plan.replacements[#plan.replacements + 1] = { parent = parent_id, nodes = nodes }
   end
   return nodes
end

-- Plan before mutating NUI so an invalid reply leaves the old tree intact.
---@param tree NuiTree
---@param parent slang-server.navigation.TreeNode?
---@param children slang-server.navigation.HierarchyEntry[]
---@param scopes table<string, slang-server.navigation.HierarchyEntry[]>
---@param expand boolean
---@return slang-server.navigation.HierarchyPlan
local function plan_update(tree, parent, children, scopes, expand)
   local plan = { tree = tree, scopes = scopes, expand = expand, visited = {}, replacements = {}, updates = {} }
   reconcile(plan, parent and parent:get_id(), true, children, false)
   return plan
end

---@param plan slang-server.navigation.HierarchyPlan
local function apply_update(plan)
   local tree = plan.tree
   local layout, labels = #plan.replacements > 0, false
   for _, replacement in ipairs(plan.replacements) do
      tree:set_nodes(replacement.nodes, replacement.parent)
   end
   -- Expand ancestors first: NUI only queues a row update for visible nodes.
   for i = #plan.updates, 1, -1 do
      local update = plan.updates[i]
      local node, wire = update.node, update.wire
      labels = labels or node.type ~= wire.type or node.declName ~= wire.declName
         or node._expandable ~= (wire.children ~= nil)
      copy_metadata(node, wire)
      if update.supplied then
         node._populated = true
         node._scope_request = nil
      end
      if update.expand and node:expand() then
         layout = true
      end
   end
   if layout then
      tree:render()
   end
   -- NUI may render only the replaced region. Label edits outside it need
   -- another pass after the pending layout changes are flushed.
   if labels then
      tree:render()
   end
end

---@param reason any
local function invalid_reply(reason)
   vim.notify("Invalid Slang hierarchy reply: " .. tostring(reason), vim.log.levels.WARN)
end

---@param id string
---@param take_focus boolean?
local function select_tree(id, take_focus)
   local _, start_linenr = M.state.tree:get_node(id)
   if not start_linenr then
      return
   end
   vim.api.nvim_win_set_cursor(M.state.split.winid, { start_linenr, 0 })
   vim.api.nvim_win_call(M.state.split.winid, function()
      vim.cmd("normal! zz")
   end)
   if take_focus then
      vim.api.nvim_set_current_win(M.state.split.winid)
   end
end

---@param tree NuiTree
---@param generation integer
---@return boolean
local function active_tree(tree, generation)
   return M.state.tree == tree and require("slang-server.navigation").session_active(M.state, generation)
end

---@param tree NuiTree
---@param generation integer
---@param id string
---@param request table
---@return slang-server.navigation.TreeNode?
local function take_pending_node(tree, generation, id, request)
   if not active_tree(tree, generation) then
      return
   end
   local node = tree:get_node(id)
   ---@cast node slang-server.navigation.TreeNode?
   if node and node._scope_request == request then
      node._scope_request = nil
      return node
   end
end

---@param tree NuiTree
---@param node slang-server.navigation.TreeNode
local function clear_loading(tree, node)
   tree:set_nodes({}, node:get_id())
   node:collapse()
   tree:render()
end

---@param tree NuiTree
---@param node slang-server.navigation.TreeNode
---@param reply slang-server.lsp.Node[]
local function plan_loaded_scope(tree, node, reply)
   return plan_update(tree, node, read_children(reply, node), {}, false)
end

---@param tree NuiTree
---@param node slang-server.navigation.TreeNode
---@param reply slang-server.lsp.Node[]
local function finish_loading(tree, node, reply)
   local ok, plan = pcall(plan_loaded_scope, tree, node, reply)
   if not ok then
      invalid_reply(plan)
      clear_loading(tree, node)
      return
   end
   node._populated = true
   apply_update(plan)
end

---@param node slang-server.navigation.TreeNode
local function lazy_open(node)
   local tree = M.state.tree
   if not tree then
      return
   end
   if node._populated then
      node:expand()
      tree:render()
      return
   end
   local navigation = require("slang-server.navigation")
   local source = navigation.state.sv_buf
   if not source then
      vim.notify("No SV buffer", vim.log.levels.ERROR)
      return
   end

   navigation.message(tree, "Loading scope...", { parent = node, hl = hl.HIER_SUBTLE })
   local request, id, generation = {}, node:get_id(), M.state.generation
   node._scope_request = request
   client.getScope(source.bufnr, {
      on_success = function(reply)
         local current = take_pending_node(tree, generation, id, request)
         if current then
            finish_loading(tree, current, reply)
         end
      end,
      on_failure = function(message)
         local current = take_pending_node(tree, generation, id, request)
         if current then
            clear_loading(tree, current)
            handlers.defaultOnFailure(message)
         end
      end,
   }, { hierPath = node.path })
end

---@param split NuiSplit
---@param tree NuiTree
local function map_keys(split, tree)
   local navigation = require("slang-server.navigation")
   ---@type table<string, slang-server.ui.Mapping>
   local mappings = {}
   local keys = assert(config.navigation and config.navigation.hierarchy.keymaps)
   navigation.add_mapping(mappings, keys.yank_path, {
         impl = function(node)
            if node and node.path then
               util.yank_and_notify(node.path)
            end
         end,
         opts = { noremap = true },
         desc = "Yank hierarchical node path",
      })
   navigation.add_mapping(mappings, keys.yank_value, {
         impl = function(node)
            if node and node.value then
               util.yank_and_notify(node.value)
            end
         end,
         opts = { noremap = true },
         desc = "Yank node value",
      })
   navigation.add_mapping(mappings, keys.yank_file, {
         impl = function(node)
            if node and node.instLoc and node.instLoc.uri then
               util.yank_and_notify(vim.uri_to_fname(node.instLoc.uri))
            end
         end,
         opts = { noremap = true },
         desc = "Yank enclosing file path",
      })
   navigation.add_mapping(mappings, keys.jump, {
         impl = function(node)
            if node and node.path then
               navigation.set_active_instance(node.path, function()
                  navigation.show_hier_location(node.path)
               end)
            end
         end,
         opts = { noremap = true },
         desc = "Jump to node in source",
      })
   navigation.add_mapping(mappings, keys.jump_to_declaration, {
         impl = function(node)
            if node and node.declLoc then
               local source_win = navigation.state.sv_win
               util.jump_loc(node.declLoc, source_win and source_win.winnr)
            end
         end,
         opts = { noremap = true },
         desc = "Jump to node declaration in source",
      })
   navigation.add_mapping(mappings, keys.toggle, {
         impl = function(node)
            if not node then
               return
            end

            if node:is_expanded() and node:collapse() then
               tree:render()
            else
               lazy_open(node)
            end
         end,
         opts = { noremap = true },
         desc = "Expand / collapse node",
      })
   navigation.add_mapping(mappings, keys.search_hierarchy, {
         impl = function()
            vim.cmd("SlangServer searchHierarchy")
         end,
         opts = { noremap = true },
         desc = "Search hierarchy",
      })
   navigation.add_mapping(mappings, keys.close, {
         impl = function()
            split:unmount()
         end,
         opts = { noremap = true },
         desc = "Close",
      })
   navigation.add_mapping(mappings, keys.help, {
         impl = function()
            util.show_help(mappings, "Hierarchy view")
         end,
         opts = { noremap = true },
         desc = "Show help",
      })

   navigation.map_keys(split, tree, mappings)
end

---@class slang-server.navigation.RevealOptions
---@field focus boolean?
---@field select boolean?

---@param tree NuiTree
---@param scopes slang-server.lsp.ScopeStep[]
---@param parts string[]
---@return slang-server.navigation.HierarchyPlan? plan
---@return slang-server.navigation.HierarchyEntry? selected
---@return integer index
local function plan_reveal(tree, scopes, parts)
   if not vim.islist(scopes) then
      error("expected a list of hierarchy scopes", 0)
   end
   local root, selected, index = nil, nil, 1
   local steps = {}
   for _, step in ipairs(scopes) do
      if not root and step.path ~= "" then
         error("missing root hierarchy scope", 0)
      end
      local children = read_children(step.children, selected)
      if selected then
         steps[selected.path] = children
      else
         root = children
      end
      if index > #parts then
         break
      end
      local child, resolved_index = hierarchy_path.resolve_child(children, parts, index, selected and selected.path)
      if not child then
         break
      end
      selected, index = child, resolved_index + 1
   end
   return root and plan_update(tree, nil, root, steps, true), selected, index
end

---@param tree NuiTree
---@param path string
---@param opts slang-server.navigation.RevealOptions
---@param scopes slang-server.lsp.ScopeStep[]
local function finish_reveal(tree, path, opts, scopes)
   local parts = hierarchy_path.split(path)
   local ok, plan, selected, index = pcall(plan_reveal, tree, scopes, parts)
   if not ok then
      invalid_reply(plan)
      return
   end
   if plan then
      apply_update(plan)
   end
   if index and index <= #parts then
      vim.notify(
         string.format(
            "Could not resolve hierarchy path '%s' at '%s' (last resolved: '%s')",
            path,
            parts[index],
            selected and selected.path or "root"
         ),
         vim.log.levels.WARN
      )
   end
   if (opts.select or opts.focus) and selected then
      select_tree(selected.path, opts.focus)
   end
end

---Reveal a hierarchy path without opening its source location.
---@param path string
---@param opts slang-server.navigation.RevealOptions?
function M.reveal(path, opts)
   opts = opts or {}
   local navigation = require("slang-server.navigation")
   local source = navigation.state.sv_buf
   if not source then
      vim.notify("No SV buffer", vim.log.levels.ERROR)
      return
   end

   local generation = M.state.generation
   local tree = M.state.tree
   if not tree then
      return
   end
   reveal_generation = reveal_generation + 1
   local request_generation = reveal_generation

   if #tree:get_nodes() == 0 then
      navigation.message(tree, "Loading hierarchy...", { hl = hl.HIER_SUBTLE })
   end
   client.getScopes(source.bufnr, {
      on_success = function(scopes)
         if reveal_generation == request_generation and active_tree(tree, generation) then
            finish_reveal(tree, path, opts, scopes)
         end
      end,
      on_failure = function(message)
         if reveal_generation == request_generation and active_tree(tree, generation) then
            handlers.defaultOnFailure(message)
         end
      end,
   }, { hierPath = path })
end

local function on_hover()
   local navigation = require("slang-server.navigation")
   if not navigation.state.open then
      return
   end

   if M.state.hover then
      M.state.hover:unmount()
   end

   local selected = M.state.tree:get_node()
   if not (selected and selected.value) then
      return
   end

   M.state.hover = ui.components.hover(selected.value)

   local event = require("nui.utils.autocmd").event
   M.state.hover:on({ event.BufLeave }, function()
      M.state.hover:unmount()
   end, { once = true })

   local line = ui.NuiLine()
   line:append(selected.value, hl.HIER_VALUE)
   line:render(M.state.hover.bufnr, -1, 1)

   M.state.hover:mount()
end

---@param top slang-server.navigation.Path The top level at which to initialise the hierarchy
---@param focus_path boolean? Move the hierarchy cursor to the resolved path
function M.show(top, focus_path)
   local navigation = require("slang-server.navigation")
   local navigation_config = config.navigation
   local split = ui.NuiSplit({
      relative = "win",
      position = navigation_config.position,
      size = navigation_config.width,
      buf_options = {
         bufhidden = "hide",
      },
      win_options = {
         signcolumn = "no",
         number = false,
         relativenumber = false,
         wrap = navigation_config.wrap,
      },
   })

   local event = require("nui.utils.autocmd").event
   split:on(event.BufUnload, navigation.on_close, { once = true })
   split:on(event.WinClosed, navigation.on_close, { once = true })
   split:on(event.CursorMoved, on_hover)

   split:mount()

   vim.api.nvim_buf_set_name(split.bufnr, "Slang-server: Hierarchy")

   local tree = ui.NuiTree({
      prepare_node = prepare_node,
      get_node_id = navigation.get_node_id,
      bufnr = split.bufnr,
   })

   map_keys(split, tree)

   M.state.split = split
   navigation.protect_window(M.state)
   M.state.tree = tree
   M.state.generation = M.state.generation + 1

   M.reveal(top, { focus = focus_path })
end

return M
