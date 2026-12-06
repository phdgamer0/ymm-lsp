-- nvim --headless -u tests/nvim/init.lua /tmp/x.ymm  (env YMM_LSP = path to ymm-lsp)
vim.filetype.add({ extension = { ymm = "ymm" } })
local bin = os.getenv("YMM_LSP") or (vim.fn.fnamemodify(debug.getinfo(1, "S").source:sub(2), ":p:h:h:h") .. "/build/ymm-lsp")
local function out(s) io.stdout:write(s .. "\n") end

vim.api.nvim_create_autocmd("FileType", { pattern = "ymm", callback = function(ev)
  vim.lsp.start({ name = "ymm-lsp", cmd = { bin }, root_dir = vim.fn.getcwd(),
    init_options = { ymm = { diagnostics = { onType = true } } } }, { bufnr = ev.buf })
end })

vim.defer_fn(function()
  local buf = vim.api.nvim_get_current_buf()
  local clients = vim.lsp.get_clients({ bufnr = buf })
  out("clients attached: " .. #clients .. (clients[1] and (" (" .. clients[1].name .. ")") or ""))
  for _, d in ipairs(vim.diagnostic.get(buf)) do
    out(string.format("diagnostic %s %s line %d col %d: %s", d.code, d.severity, d.lnum, d.col, (d.message:gsub("\n", " | "))))
  end
  local function pos(l, c) return { textDocument = vim.lsp.util.make_text_document_params(buf), position = { line = l, character = c } } end
  local function labels(r)
    local items = r and r[1] and r[1].result or {}
    if items.items then items = items.items end
    local t = {}
    for i, it in ipairs(items) do if i <= 8 then t[#t + 1] = it.label end end
    return table.concat(t, ",") .. " (" .. #items .. " items)"
  end
  -- line 3 (0-based 2) is "   Raylib." ; line 4 is "   Raylib.Vector2."
  out("completion after Raylib.: " .. labels(vim.lsp.buf_request_sync(buf, "textDocument/completion", pos(2, 10), 5000)))
  out("completion after Raylib.Vector2.: " .. labels(vim.lsp.buf_request_sync(buf, "textDocument/completion", pos(3, 18), 5000)))
  local h = vim.lsp.buf_request_sync(buf, "textDocument/hover", pos(4, 12), 5000)
  out("hover: " .. ((h and h[1] and h[1].result and h[1].result.contents.value or "none"):gsub("\n", " | ")))
  local s = vim.lsp.buf_request_sync(buf, "textDocument/signatureHelp", pos(4, 20), 5000)
  out("signature: " .. (s and s[1] and s[1].result and s[1].result.signatures[1].label or "none"))
  local ds = vim.lsp.buf_request_sync(buf, "textDocument/documentSymbol", { textDocument = vim.lsp.util.make_text_document_params(buf) }, 5000)
  out("symbols: " .. #(ds and ds[1] and ds[1].result or {}))
  vim.cmd("qa!")
end, 4000)
