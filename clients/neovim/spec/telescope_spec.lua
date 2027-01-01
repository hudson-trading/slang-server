describe("Telescope hierarchy search", function()
   it("passes the prompt to the server and delivers matches before completing", function()
      -- Capture the finder without requiring the optional Telescope plugin.
      local finder
      package.loaded["telescope.actions"] = {}
      package.loaded["telescope.actions.state"] = {}
      package.loaded["telescope.pickers.entry_display"] = { create = function() end }
      package.loaded["telescope.sorters"] = { empty = function() end }
      package.loaded["telescope.pickers"] = {
         new = function(_, opts)
            finder = opts.finder
            return { find = function() end }
         end,
      }

      local respond
      require("slang-server.navigation.pickers.telescope").open({
         search = function(query, callback)
            assert.are.equal("worker", query)
            respond = callback
         end,
      })

      local events = {}
      finder("worker", function(entry)
         table.insert(events, entry.value.path)
      end, function()
         table.insert(events, "complete")
      end)
      assert.are.same({}, events)
      respond({ matches = { { path = "top.worker_a" }, { path = "top.worker_b" } } })
      assert.are.same({ "top.worker_a", "top.worker_b", "complete" }, events)
      finder:close()
   end)
end)
