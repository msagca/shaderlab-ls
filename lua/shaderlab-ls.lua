-- Provisioning for the server executable: what decides whether the one in build/ is the one this checkout should
-- be serving, and downloads or builds it when it is not. It lives here rather than in lsp/shaderlab_ls.lua because
-- it has to run without it. That config is read when the first shader is opened, which is far too late to notice
-- that an install or an update left nothing to run: the work belongs to the install, in the background, not to the
-- first shader anyone opens. plugin/shaderlab-ls.lua calls refresh() for that; the config calls executable(), so
-- opening a shader still checks and nothing depends on the eager pass having run.
local M = {}

local here = vim.fn.fnamemodify(debug.getinfo(1, 'S').source:sub(2), ':p')
local root = vim.fs.dirname(vim.fs.dirname(here))  -- lua/shaderlab-ls.lua, so the repository is two levels up
local windows = vim.fn.has 'win32' == 1
local built = vim.fs.joinpath(root, 'build', windows and 'shaderlab-ls.exe' or 'shaderlab-ls')
local sources = vim.fs.joinpath(root, 'src')
local repository = 'msagca/shaderlab-ls'
local marker = vim.fs.joinpath(root, 'build', '.release')  -- the release version the executable beside it came from

M.root = root

-- Where release assets are downloaded from, one folder per tag. The plugin tests point it at a local folder.
M.releases = ('https://github.com/%s/releases/download'):format(repository)

-- The name of the LSP config to restart once an executable lands. lsp/shaderlab_ls.lua overwrites it with its own
-- file name, so a renamed copy restarts itself; until something enables that name, restarting is a no-op anyway.
M.name = 'shaderlab_ls'

local function mtime(path)
  local stat = vim.uv.fs_stat(path)
  return stat and stat.mtime.sec or nil
end

-- Nothing builds this repository on its own: a plugin manager checks it out and leaves it, so after an update the
-- executable in build/ is older than the sources it was built from and quietly keeps serving the previous version.
-- Comparing the two mtimes is what a build system does anyway, and it needs no stamp file, no git and no cooperation
-- from whatever moved the checkout: a plain `git pull` is caught as readily as vim.pack's update.
-- Only what the build reads counts. A file it ignores, such as a CLAUDE.md under src/, would mark the executable
-- stale with nothing for the build to relink, and every session would start with a build.
local function build_input(name)
  return name == 'CMakeLists.txt' or name:match '%.cmake$' or name:match '%.[ch]pp$' or name:match '%.[hc]$'
    or name:match '%.inl$' or name:match '%.inc$'
end

local function newest_source()
  local newest = 0
  for _, name in ipairs { 'CMakeLists.txt', 'CMakePresets.json' } do
    newest = math.max(newest, mtime(vim.fs.joinpath(root, name)) or 0)
  end
  -- Every level: a depth limit would quietly leave out whatever is nested deeper than it.
  for path, kind in vim.fs.dir(sources, { depth = math.huge }) do
    if kind == 'file' and build_input(vim.fs.basename(path)) then
      newest = math.max(newest, mtime(vim.fs.joinpath(sources, path)) or 0)
    end
  end
  return newest
end

-- Set vim.g.shaderlab_ls_auto_build = false to be told about a stale executable rather than have one built.
-- `require` keeps this module, and the state in it, across the restarts that re-read lsp/shaderlab_ls.lua. The
-- state still lives in a global, because a plugin reloader that clears package.loaded runs this file again: with a
-- fresh table, a session would forget the build it has running and start another over it, or retry, on every
-- reload, one that cannot succeed.
local state = _G.__shaderlab_ls or {}
_G.__shaderlab_ls = state
local log = vim.fs.joinpath(vim.fn.stdpath 'log', 'shaderlab-ls-build.log')

vim.api.nvim_create_user_command('ShaderlabLsBuildLog', function()
  if not vim.uv.fs_stat(log) then
    vim.notify('shaderlab-ls: no build has been run in this profile yet', vim.log.levels.WARN)
    return
  end
  vim.cmd('tabedit ' .. vim.fn.fnameescape(log))
  vim.bo.modifiable = false
end, { desc = 'Open the last shaderlab-ls build log' })

-- Both streams, always, and kept on disk. cmake, the build tool and the compilers write most of what went wrong to stdout,
-- so reporting result.stderr alone reported almost nothing: a failed build looked like a silent one.
local function report(result)
  local lines = {}
  for _, line in ipairs(vim.split((result.stdout or '') .. (result.stderr or ''), '\n')) do
    lines[#lines + 1] = (line:gsub('\r$', ''))
  end
  pcall(vim.fn.mkdir, vim.fs.dirname(log), 'p')
  pcall(vim.fn.writefile, lines, log)
  if result.code == 0 then
    state.error = nil
    vim.notify 'shaderlab-ls built'
    return
  end
  state.error = ('the build failed (exit %d)'):format(result.code)
  -- Ninja stops at the first failure and prints it last, and MSBuild ends on a summary of the errors, so the end of
  -- the output is the error itself.
  local tail = {}
  for i = #lines, 1, -1 do
    if lines[i]:match '%S' then
      table.insert(tail, 1, lines[i])
      if #tail >= 20 then break end
    end
  end
  -- The one failure worth naming: something else still has the executable open, so no build can replace it.
  local held = vim.iter(lines):any(function(line) return line:find('LNK1104', 1, true) ~= nil end)
  vim.notify(
    ('shaderlab-ls build failed (exit %d). Full log: %s (:ShaderlabLsBuildLog)%s\n%s'):format(
      result.code,
      log,
      held and '\nAnother process is holding the executable; close other editors running this server.' or '',
      table.concat(tail, '\n')
    ),
    vim.log.levels.ERROR
  )
end

-- Images left behind by a build, newest first. A session that ended mid-build leaves one of these and no `built`,
-- and it is then the only executable there is, so it is found rather than swept.
local function moved_images()
  local directory = vim.fs.dirname(built)
  local found = {}
  if vim.uv.fs_stat(directory) then
    for entry in vim.fs.dir(directory) do
      if entry:match '^shaderlab%-ls%.old%-' then found[#found + 1] = vim.fs.joinpath(directory, entry) end
    end
  end
  table.sort(found, function(a, b) return (mtime(a) or 0) > (mtime(b) or 0) end)
  return found
end

-- A running server holds its own image open, and the linker cannot write over it: Windows fails the link outright
-- with LNK1104, Linux with ETXTBSY. Both allow the file to be *renamed* while it runs, which frees the name for
-- the linker and leaves the running process on the old image until it exits. Stopping the client first is not a
-- substitute: the client list empties before the process does, and an incremental build links seconds later.
local function move_aside()
  if not vim.uv.fs_stat(built) then return end
  local moved = (built:gsub('%.exe$', '')) .. '.old-' .. tostring(vim.uv.hrtime()):sub(-6) .. (windows and '.exe' or '')
  -- Just after the server starts, Windows can refuse the rename for a moment: something, most likely a virus scanner
  -- looking at the new process, has the file open without letting it be renamed. So it is tried for up to two
  -- seconds, which only ever blocks in that case. fs_rename reports a failure by returning nil, not by raising.
  for _ = 1, 20 do
    if vim.uv.fs_rename(built, moved) then
      state.aside = moved
      return
    end
    vim.uv.sleep(100)
  end
end

-- A build that fails must leave what was working exactly where it was. Moving the old executable out of the way is
-- otherwise a way to destroy it: nothing at `built`, nothing on PATH, and a merely stale server has become no
-- server at all. Nothing is deleted until a build has succeeded, for the same reason.
local function restore_aside()
  if state.aside and not vim.uv.fs_stat(built) then pcall(vim.uv.fs_rename, state.aside, built) end
  state.aside = nil
end

local function discard_aside()
  state.aside = nil
end

-- Deletes the images builds moved aside, once there is an executable at `built` to run instead. Windows refuses to
-- delete an image a process is still running from, and the server this session ran until its restart is one, for
-- the moment it takes to exit; so a sweep that leaves any behind tries again, `tries` more times.
local function sweep(tries)
  if not mtime(built) then return end
  local left = false
  for _, path in ipairs(moved_images()) do
    if not vim.uv.fs_unlink(path) then left = true end
  end
  if left and (tries or 0) > 0 then vim.defer_fn(function() sweep(tries - 1) end, 2000) end
end

-- Bring the clients onto whatever is at `built` now. Re-enabling re-reads the config and runs it over the loaded
-- buffers, so a shader opened while the work was in flight ends up with a client even though it never had one:
-- root_dir refuses to start a server there is no executable for, and this is the pass that comes back with one.
-- Guarded, because provisioning also happens at startup, where nothing may have enabled the config at all, and
-- enabling one that was never asked for would attach this server to buffers of its own accord.
local function restart()
  if not vim.lsp.is_enabled(M.name) then return end
  vim.lsp.enable(M.name, false)
  vim.lsp.enable(M.name)
end

-- The state above is per process, but build/ is shared by every Neovim running this checkout. Two started after
-- the same update would both find the executable stale, and both would move it aside and build or unpack into
-- build/ at once. Whoever creates this file first does the work; the others wait for it to go, then pick up what
-- was left. It holds its owner's pid and host, so a lock left by a Neovim that died mid-build is not waited on.
local lock = vim.fs.joinpath(root, 'build', '.lock')
local lock_lifetime = 2 * 60 * 60  -- seconds; longer than any build, so an older lock was left behind

local function take_lock()
  pcall(vim.fn.mkdir, vim.fs.dirname(lock), 'p')
  local fd = vim.uv.fs_open(lock, 'wx', 420)
  if not fd then return false end
  vim.uv.fs_write(fd, ('%d %s\n'):format(vim.fn.getpid(), vim.uv.os_gethostname() or ''))
  vim.uv.fs_close(fd)
  state.locked = true
  return true
end

local function drop_lock()
  if state.locked then pcall(vim.uv.fs_unlink, lock) end
  state.locked = nil
end

-- Whether the lock's owner is gone. Its pid can only be checked on its own host: a checkout on a shared drive may
-- be locked from another machine, and age alone answers for that.
local function abandoned()
  local age = os.time() - (mtime(lock) or 0)
  if age > lock_lifetime then return true end
  local ok, lines = pcall(vim.fn.readfile, lock)
  local pid, host = ((ok and lines[1]) or ''):match '^(%d+)%s*(.-)%s*$'
  if not pid or host ~= (vim.uv.os_gethostname() or '') then return false end
  local alive, _, name = vim.uv.kill(tonumber(pid), 0)
  return not alive and name == 'ESRCH'
end

vim.api.nvim_create_autocmd('VimLeavePre', { callback = drop_lock, desc = 'Release the shaderlab-ls build lock' })

local function finish()
  state.running = false
  drop_lock()
  restart()
  -- After the restart, not before: until then the old server may still be running from a moved image.
  sweep(15)
end

local function build()
  -- By full path: both scripts locate the repository from their own, and cmd.exe does not look in the working
  -- directory for a script when NoDefaultCurrentDirectoryInExePath is set.
  local script = vim.fs.joinpath(root, windows and 'build.cmd' or 'build.sh')
  local cmd = windows and { 'cmd.exe', '/c', script } or { 'sh', script }
  -- Scheduled, so a client this build was resolved for has spawned before the executable moves underneath it.
  vim.schedule(function()
    move_aside()
    vim.notify('shaderlab-ls: building in ' .. root)
    local started = os.time()
    vim.system(cmd, { cwd = root, text = true }, function(result)
      vim.schedule(function()
        if result.code == 0 then
          -- A build with nothing to relink, after a change to a CMake file say, leaves the executable as old as it
          -- was, and so still stale by the mtimes. It is current for the sources as they stood when the build
          -- started, so it is dated then.
          if (mtime(built) or started) < started then pcall(vim.uv.fs_utime, built, started, started) end
          discard_aside()
          pcall(os.remove, marker)  -- what is at `built` is this checkout's now, not a release
        else
          restore_aside()
        end
        report(result)
        -- Restart onto what was just linked. The server ran from the moved image throughout, so the only gap is
        -- here, rather than for the length of a build.
        finish()
      end)
    end)
  end)
end

-- Releases carry a binary for the platforms CI builds, so a checkout does not oblige anyone to install a C++
-- toolchain to get a diagnostic. Set vim.g.shaderlab_ls_download = false to always build from the checkout instead.
local function release_version()
  local ok, lines = pcall(vim.fn.readfile, vim.fs.joinpath(root, 'CMakeLists.txt'))
  if not ok then return nil end
  -- The project() call, so a three-part cmake_minimum_required cannot answer for it. The whole call, however it is
  -- spread over lines, and in any case, as CMake reads command names.
  local text = table.concat(lines, '\n'):gsub('#[^\n]*', '')
  for name, arguments in text:gmatch '([%w_]+)%s*(%b())' do
    if name:lower() == 'project' then return arguments:match 'VERSION%s+(%d+%.%d+%.%d+)' end
  end
end

-- The release asset for this machine, or nothing when no release covers it: only x86-64 Windows and Linux are
-- built, so everything else builds from source as before.
local function asset_for(version)
  local machine = vim.uv.os_uname().machine
  if machine ~= 'x86_64' and machine ~= 'AMD64' then return nil end
  if windows then return ('shaderlab-ls-v%s-windows-x64.zip'):format(version) end
  if vim.fn.has 'linux' == 1 then return ('shaderlab-ls-v%s-linux-x64.tar.gz'):format(version) end
end

local function installed_release()
  local ok, lines = pcall(vim.fn.readfile, marker)
  return ok and lines[1] or nil
end

-- Downloaded, checked against the release's own SHA256SUMS, and only then unpacked over the executable. An archive
-- that does not match what the release says it is never reaches disk as a program.
local function download(version, done)
  local asset = asset_for(version)
  if not asset then return done(false, 'no released binary for this platform') end
  local base = ('%s/v%s'):format(M.releases, version)
  local scratch = vim.fn.tempname()
  vim.fn.mkdir(scratch, 'p')
  local archive = vim.fs.joinpath(scratch, asset)
  local sums = vim.fs.joinpath(scratch, 'SHA256SUMS')
  vim.notify('shaderlab-ls: downloading ' .. asset)
  -- A network that drops packets silently would otherwise hold curl, and with it every server start this session,
  -- for good: curl gives up on a connection that does not open or a transfer that stalls for a minute, and the
  -- whole attempt has a ceiling besides.
  local fetch = {
    'curl', '-sfL', '--retry', '2', '--connect-timeout', '30', '--speed-limit', '1', '--speed-time', '60',
    '-o', archive, base .. '/' .. asset, '-o', sums, base .. '/SHA256SUMS',
  }
  vim.system(fetch, { text = true, timeout = 10 * 60 * 1000 }, function(result)
    vim.schedule(function()
      if result.code ~= 0 then return done(false, 'could not download ' .. asset) end
      local handle = io.open(archive, 'rb')
      local bytes = handle and handle:read 'a'
      if handle then handle:close() end
      if not bytes then return done(false, 'could not read the downloaded archive') end
      local want
      for _, line in ipairs(vim.fn.readfile(sums)) do
        local sum, named = line:match '^(%x+)%s+%*?(.+)$'
        if named == asset then want = sum end
      end
      if not want then return done(false, 'SHA256SUMS does not mention ' .. asset) end
      if want ~= vim.fn.sha256(bytes) then return done(false, 'checksum mismatch for ' .. asset) end
      local directory = vim.fs.dirname(built)
      vim.fn.mkdir(directory, 'p')
      move_aside()  -- the same reason a build needs it: this replaces an executable that may be running
      -- Windows ships bsdtar, which reads zips, in System32 since Windows 10 1803. It is named by full path because
      -- Git's GNU tar, which does not read them, is often first on PATH. Expand-Archive is no substitute: a Neovim
      -- started from PowerShell 7 hands Windows PowerShell a PSModulePath that loads 7's Archive module, which fails
      -- there on a .NET method that only exists in 7.
      local unpack = windows
          and { vim.fs.joinpath(vim.env.SystemRoot or 'C:\\Windows', 'System32', 'tar.exe'), '-xf', archive, '-C', directory }
        or { 'tar', '-xzf', archive, '-C', directory }
      vim.system(unpack, { text = true }, function(unpacked)
        vim.schedule(function()
          if unpacked.code ~= 0 or not vim.uv.fs_stat(built) then
            pcall(vim.uv.fs_unlink, built)
            restore_aside()
            -- tar's own words, which say whether the archive or the folder was the trouble.
            local why = vim.trim(((unpacked.stderr or ''):gsub('%s+', ' ')))
            if why == '' and unpacked.code == 0 then why = 'no executable in it' end
            return done(false, ('could not unpack %s%s'):format(asset, why ~= '' and ' (' .. why .. ')' or ''))
          end
          -- Unpacking is not running. A Linux binary links against the glibc of the runner that built it, and an
          -- older distribution cannot load it; kept, it would be current from here on and fail at every start.
          -- Running it once is what tells, and a build is the fallback.
          local ran, started = pcall(vim.system, { built, '--version' }, { text = true, timeout = 10000 }, function(checked)
            vim.schedule(function()
              if checked.code ~= 0 then
                pcall(vim.uv.fs_unlink, built)
                restore_aside()
                return done(false, ('the released %s does not run here (exit %d)'):format(asset, checked.code))
              end
              discard_aside()
              pcall(vim.fn.writefile, { version }, marker)
              done(true)
            end)
          end)
          if not ran then
            pcall(vim.uv.fs_unlink, built)
            restore_aside()
            done(false, ('the released %s does not run here: %s'):format(asset, started))
          end
        end)
      end)
    end)
  end)
end

-- A release if there is one for this machine, the checkout's own build otherwise, and the build as the fallback
-- when a download cannot be had at all: offline, behind a proxy, or a platform with no asset.
-- Whether what is at `built` is what this checkout should be serving. A released binary is current for the version
-- it was released as: sources that moved on since that tag are unreleased, and rebuilding for them would demand the
-- toolchain the release exists to spare people; bump the version, or set vim.g.shaderlab_ls_download = false, to
-- build what is in the checkout instead.
local function current()
  local have = mtime(built)
  if not have then return false end
  if installed_release() ~= nil and installed_release() == release_version() then return true end
  return have >= newest_source()
end

-- Another Neovim holds the lock: wait for it to go, then take what that one left. Its failures are its own to
-- report, and building again here would only repeat them, so this one reports staleness and goes no further.
local function wait_for_lock()
  if vim.uv.fs_stat(lock) and not abandoned() then return vim.defer_fn(wait_for_lock, 1000) end
  if not current() then
    state.error = 'another Neovim was providing the executable, and what it left is not current'
    vim.notify('shaderlab-ls: ' .. state.error, vim.log.levels.WARN)
  end
  finish()
end

-- A release if there is one for this machine, the checkout's own build otherwise, and the build as the fallback
-- when a download cannot be had at all: offline, behind a proxy, or a platform with no asset.
local function provide()
  state.attempted = true
  state.running = true
  local version = release_version()
  local buildable = vim.g.shaderlab_ls_auto_build ~= false
  local downloadable = vim.g.shaderlab_ls_download ~= false and version and asset_for(version)
  if not downloadable and not buildable then
    state.running = false
    state.error = 'the executable is out of date and neither downloading nor building is enabled'
    vim.notify('shaderlab-ls: ' .. state.error, vim.log.levels.WARN)
    return
  end
  if not take_lock() then
    if not abandoned() then
      vim.notify 'shaderlab-ls: another Neovim is providing the executable; waiting for it'
      return wait_for_lock()
    end
    pcall(vim.uv.fs_unlink, lock)
    if not take_lock() then return wait_for_lock() end  -- another one took it over first
  end
  if not downloadable then return build() end
  download(version, function(ok, err)
    if ok then
      state.error = nil
      vim.notify('shaderlab-ls: installed v' .. version)
      return finish()
    end
    if buildable then
      vim.notify(('shaderlab-ls: %s; building from the checkout instead'):format(err), vim.log.levels.WARN)
      return build()
    end
    state.error = err
    vim.notify('shaderlab-ls: ' .. err, vim.log.levels.ERROR)
    state.running = false
    drop_lock()
  end)
end

--- Provide the executable if what is there is missing or behind, and restart the server when one lands.
--- Nothing blocks: the download or build runs in the background and reports for itself.
--- @param force boolean? attempt again even though this session already has. An update replaces the sources under
--- a checkout that was provisioned earlier in the session, and the one attempt it is otherwise allowed is spent.
function M.refresh(force)
  if not vim.uv.fs_stat(sources) then return end  -- the config file alone, copied somewhere, not the repository
  if force then state.attempted = nil end
  if state.running then return end
  -- Once a session, for what an earlier one could not delete: Windows had it running until that session ended.
  if not state.swept then
    state.swept = true
    sweep()
  end
  if state.attempted then return end
  -- A current executable settles the question for the session as an attempt does. Otherwise every client start,
  -- one per shader opened, would walk src/ again; an update mid-session asks again with force.
  state.attempted = true
  if current() then return end
  provide()
end

--- The executable to run right now, provisioning in the background if it is missing or behind. Until that lands,
--- the stale executable is better than nothing: the one at `built`, or the newest image a build moved out of the
--- way, whether this session's or one left by a session that ended mid-build. Failing both, a shaderlab-ls on PATH.
--- @return string
function M.executable()
  if not vim.uv.fs_stat(sources) then return 'shaderlab-ls' end
  M.refresh()
  if mtime(built) then return built end
  return moved_images()[1] or 'shaderlab-ls'
end

--- What :checkhealth reports, read without providing anything: a health check that set a build off would be
--- reporting on the state it had just changed.
function M.status()
  local release = installed_release()
  return {
    checkout = vim.uv.fs_stat(sources) ~= nil,
    built = mtime(built) and built or nil,
    moved = moved_images()[1],
    current = current(),
    version = release_version(),
    release = release,
    asset = release_version() and asset_for(release_version()) or nil,
    running = state.running == true,
    attempted = state.attempted == true,
    error = state.error,
    log = vim.uv.fs_stat(log) and log or nil,
  }
end

return M
