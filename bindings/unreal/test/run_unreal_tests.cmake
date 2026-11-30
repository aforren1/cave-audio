# run_unreal_tests.cmake - the Unreal binding's automation suite, headless, under ctest.
#
#   cmake -DUNREAL_ROOT=<UE install> -DREPO=<repo root> -DPROJECT_DIR=<scratch> -DMIN_TESTS=<n>
#         [-DNDISPLAY=ON] [-DCLUSTER_PROBE=OFF] [-DPACKAGE=ON] [-DPLUGINS_FROM=<dir>]
#         [-DAUTOMATION_TIMEOUT=<s>] [-DCLUSTER_TIMEOUT=<s>] [-DPROBE_EXTRA_ARGS=<switch>]
#         -P run_unreal_tests.cmake
#
# A launch that runs into its timeout is stopped WITH the editor behind it: see
# stop_scratch_processes.ps1 beside this file. Only a process that names PROJECT_DIR on its command
# line can be stopped, so never point PROJECT_DIR at a project you work in.
#
# PLUGINS_FROM is the folder that holds BwAudio/ and BwAudioNDisplay/. It defaults to the repo's
# bindings/unreal. Point it at build/unreal/plugins, the tree tools/unreal/pack.ps1 stages, to run
# the suite against exactly what a release ships: that is the check that the zip is complete.
#
# The Unreal counterpart of bindings/unity/test~/run_unity_tests.cmake. It stages a throwaway
# host project, builds it, runs the editor headless, and judges the run from the automation
# REPORT, with a floor on the test count. The editor's exit code alone is not the verdict: a run
# that discovered no tests exits 0.
#
#   1. STAGE. bindings/unreal/test/BwaTestHost (the tests and a probe) is copied into PROJECT_DIR,
#      and the plugin is COPIED into its Plugins folder. Copied, not linked: UnrealBuildTool
#      writes Binaries/ and Intermediate/ beside a plugin's sources, and two host projects
#      building one linked plugin would overwrite each other's modules. The scratch copy keeps
#      its build output between runs, so only changed sources recompile.
#   2. BUILD the editor target with UnrealBuildTool.
#   3. RUN "Automation RunTests BwAudio" in UnrealEditor-Cmd with -NullRHI and -nosound. Every
#      test runs on the manual or the null sink: no audio device is opened.
#   4. JUDGE index.json: no test failed or was skipped, and at least MIN_TESTS ran.
#   5. NDISPLAY=ON also enables nDisplay and the BwAudioNDisplay companion, which adds the
#      nDisplay tests, and then (CLUSTER_PROBE, on by default) launches a real two-node nDisplay
#      cluster on this machine, headless, TWICE. The first launch checks that exactly the primary
#      node owns audio. The second is a cluster REHEARSAL: the primary's device is one that cannot
#      exist, and -BwaDeskFallback lets that node, and only that node, take the desk fallback.
#      Without NDISPLAY the companion is still IN the project's Plugins folder, as a release unzips
#      it, and the run fails if Unreal mounted it or nDisplay: it must stay off until a project asks.
#   6. PACKAGE=ON also cooks and stages the game, runs the staged executable, and checks that the
#      native engine loads there and finds a loose layout and a loose audio file.
#
# THE PROBE AND THE COMMAND LINE. The probe's engine sets no machine settings. It runs on the host
# project's (Config/DefaultGame.ini: the offline sink, and a layout file that does not exist) plus
# the -Bwa switches this script puts on each command line. -BwaLayout= names the real layout, a
# file with a SPACE in its name, so the value has to survive quoting to load at all: a probe that
# reports channels=4 has read the ini and the override. The two ways to quote are both used:
# -BwaLayout="a b" on one launch and "-BwaLayout=a b" on another.
#
# -NoHotReloadFromIDE: UnrealBuildTool refuses to build an editor target while ANY editor on the
# same engine has Live Coding active, because it keys the check on the engine's editor binary. The
# scratch project's modules are not loaded by that editor, so the guard does not apply to it.
cmake_minimum_required(VERSION 3.21)

foreach(var UNREAL_ROOT REPO PROJECT_DIR MIN_TESTS)
  if(NOT DEFINED ${var} OR "${${var}}" STREQUAL "")
    message(FATAL_ERROR "run_unreal_tests: -D${var}= is required")
  endif()
endforeach()
if(NOT DEFINED CLUSTER_PROBE)
  set(CLUSTER_PROBE ON)
endif()

file(TO_CMAKE_PATH "${UNREAL_ROOT}" UNREAL_ROOT)
file(TO_CMAKE_PATH "${REPO}" REPO)
file(TO_CMAKE_PATH "${PROJECT_DIR}" PROJECT_DIR)
set(BUILD_BAT "${UNREAL_ROOT}/Engine/Build/BatchFiles/Build.bat")
set(RUN_UAT "${UNREAL_ROOT}/Engine/Build/BatchFiles/RunUAT.bat")
set(EDITOR "${UNREAL_ROOT}/Engine/Binaries/Win64/UnrealEditor-Cmd.exe")
foreach(f "${BUILD_BAT}" "${EDITOR}")
  if(NOT EXISTS "${f}")
    message(FATAL_ERROR "run_unreal_tests: '${f}' does not exist. UNREAL_ROOT must be the folder that holds Engine/.")
  endif()
endforeach()

# The engine is build output. Without it the plugin does not compile, and the message UBT gives
# for that is three screens down a build log.
if(NOT DEFINED PLUGINS_FROM OR "${PLUGINS_FROM}" STREQUAL "")
  set(PLUGINS_FROM "${REPO}/bindings/unreal")
endif()
file(TO_CMAKE_PATH "${PLUGINS_FROM}" PLUGINS_FROM)
set(PLUGIN "${PLUGINS_FROM}/BwAudio")
foreach(f "Binaries/ThirdParty/BwAudioLibrary/Win64/bw_audio.dll"
          "Source/ThirdParty/BwAudioLibrary/Win64/bw_audio.lib"
          "Source/ThirdParty/BwAudioLibrary/include/bw_audio.h")
  if(NOT EXISTS "${PLUGIN}/${f}")
    message(FATAL_ERROR "run_unreal_tests: the engine is not staged into the plugin (missing ${PLUGIN}/${f}). "
                        "Build the bw_audio target, which stages it, or run tools/unreal/stage.ps1.")
  endif()
endforeach()

# ---- 1. stage ----------------------------------------------------------------------------------
# The scratch copy is made to match the repo BY CONTENT, one file at a time. A file that differs is
# copied and gets a NEW timestamp. A file that does not is left alone. A file the repo no longer
# has is deleted. UnrealBuildTool decides what to rebuild from timestamps alone, so a copy that
# preserved them (file(COPY) does) leaves a stale module behind whenever the scratch copy is
# NEWER than the repo: after an in-place edit there, or after the repo went back to an older
# file. This suite was caught by exactly that once, running a mutated build it had "restored".
function(bwa_mirror src dst)
  file(GLOB_RECURSE want RELATIVE "${src}" "${src}/*")
  foreach(rel IN LISTS want)
    # UnrealBuildTool's own output, should a repo copy ever be built in place.
    if(rel MATCHES "(^|/)Intermediate/" OR rel MATCHES "^Binaries/Win64/")
      continue()
    endif()
    get_filename_component(dir "${dst}/${rel}" DIRECTORY)
    file(MAKE_DIRECTORY "${dir}")
    file(COPY_FILE "${src}/${rel}" "${dst}/${rel}" ONLY_IF_DIFFERENT)
  endforeach()
  # Sources only: the build output and the suite's own files under the copy stay.
  if(EXISTS "${dst}/Source")
    file(GLOB_RECURSE have RELATIVE "${dst}" "${dst}/Source/*")
    foreach(rel IN LISTS have)
      if(NOT EXISTS "${src}/${rel}")
        file(REMOVE "${dst}/${rel}")
      endif()
    endforeach()
  endif()
endfunction()

file(MAKE_DIRECTORY "${PROJECT_DIR}/Plugins")
bwa_mirror("${REPO}/bindings/unreal/test/BwaTestHost" "${PROJECT_DIR}")
bwa_mirror("${PLUGIN}" "${PROJECT_DIR}/Plugins/BwAudio")

# The companion is ALWAYS in the Plugins folder, because that is what installing a release gives
# every project: one zip, both folders. Only the project file differs. Unreal enables a plugin it
# finds there unless the descriptor says "EnabledByDefault": false, and the companion depends on
# nDisplay, so a descriptor that lost that line would turn nDisplay on in a project that never
# asked. Step 4 checks the plain run's log for exactly that.
bwa_mirror("${PLUGINS_FROM}/BwAudioNDisplay" "${PROJECT_DIR}/Plugins/BwAudioNDisplay")
set(plugins "{ \"Name\": \"BwAudio\", \"Enabled\": true }")
if(NDISPLAY)
  string(APPEND plugins ", { \"Name\": \"nDisplay\", \"Enabled\": true }, { \"Name\": \"BwAudioNDisplay\", \"Enabled\": true }")
  # BwaTests.Build.cs reads this marker and links the nDisplay tests.
  file(WRITE "${PROJECT_DIR}/ndisplay.enabled" "1")
else()
  file(REMOVE "${PROJECT_DIR}/ndisplay.enabled")
endif()
set(UPROJECT "${PROJECT_DIR}/BwaTestHost.uproject")
file(WRITE "${UPROJECT}" "{
	\"FileVersion\": 3,
	\"EngineAssociation\": \"\",
	\"Description\": \"Throwaway host project for the BwAudio automation suite. Staged by run_unreal_tests.cmake.\",
	\"Modules\": [
		{ \"Name\": \"BwaTestHost\", \"Type\": \"Runtime\", \"LoadingPhase\": \"Default\" },
		{ \"Name\": \"BwaTests\", \"Type\": \"Editor\", \"LoadingPhase\": \"Default\" }
	],
	\"Plugins\": [ ${plugins} ]
}
")
file(TO_NATIVE_PATH "${UPROJECT}" UPROJECT_NATIVE)

# Every launch below goes through cmd.exe or a bootstrap executable, and execute_process's TIMEOUT
# kills only the process it started. The editor or game behind it would live on and hold this
# scratch project and the UnrealBuildTool mutex, so the NEXT run fails. stop_scratch_processes.ps1
# stops a process only when its image name is one of `names` AND its command line names this
# scratch folder. No other Unreal process can match: an editor open on another project does not
# have this folder on its command line.
set(STOP_PS1 "${CMAKE_CURRENT_LIST_DIR}/stop_scratch_processes.ps1")
set(SCRATCH_NAMES "UnrealEditor-Cmd.exe,BwaTestHost.exe")
file(TO_NATIVE_PATH "${PROJECT_DIR}" PROJECT_DIR_NATIVE)
function(bwa_stop_scratch_processes why)
  execute_process(
    COMMAND powershell -NoProfile -ExecutionPolicy Bypass -File "${STOP_PS1}" -Under "${PROJECT_DIR_NATIVE}" -Names "${SCRATCH_NAMES}"
    RESULT_VARIABLE stop_rc OUTPUT_VARIABLE stop_out ERROR_VARIABLE stop_err TIMEOUT 120)
  string(STRIP "${stop_out}${stop_err}" stop_out)
  if(NOT stop_out STREQUAL "")
    message(STATUS "run_unreal_tests: ${why}:\n${stop_out}")
  endif()
  if(NOT stop_rc EQUAL 0)
    message(WARNING "run_unreal_tests: could not stop every process a launch left behind (${stop_rc}). Look for "
                    "UnrealEditor-Cmd.exe with '${PROJECT_DIR_NATIVE}' on its command line before the next run.")
  endif()
endfunction()

# A result that is not a number is CMake's own text for a launch it had to end. One such result
# among several (the two cluster nodes) is enough. It fails the run, whatever the launch wrote
# before it hung: a process that logs its result and then never exits is a finding, and a pass
# read from its log would hide it.
function(bwa_after_launch what timeout results log)
  foreach(r IN LISTS results)
    if(NOT r MATCHES "^-?[0-9]+$")
      message(STATUS "run_unreal_tests: ${what} did not finish in ${timeout} s (${r})")
      bwa_stop_scratch_processes("stopping what ${what} left running")
      message(FATAL_ERROR "run_unreal_tests: ${what} did not finish in ${timeout} s and was stopped. See ${log}")
    endif()
  endforeach()
endfunction()

# A run that was ended from outside (ctest's own timeout, Ctrl-C) never reached the line above.
bwa_stop_scratch_processes("a previous run into this folder left processes running")

# The launch timeouts in seconds. Overridable for a slow machine, and to force one in a check of
# the cleanup above.
if(NOT DEFINED AUTOMATION_TIMEOUT)
  set(AUTOMATION_TIMEOUT 1500)
endif()
if(NOT DEFINED CLUSTER_TIMEOUT)
  set(CLUSTER_TIMEOUT 600)
endif()

# ---- 2. build ----------------------------------------------------------------------------------
message(STATUS "run_unreal_tests: building BwaTestHostEditor (the log is ${PROJECT_DIR}/build.log)")
execute_process(
  COMMAND "${BUILD_BAT}" BwaTestHostEditor Win64 Development "-project=${UPROJECT_NATIVE}" -waitmutex -NoHotReloadFromIDE
  RESULT_VARIABLE rc OUTPUT_FILE "${PROJECT_DIR}/build.log" ERROR_FILE "${PROJECT_DIR}/build.log" TIMEOUT 2400)
if(NOT rc EQUAL 0)
  file(STRINGS "${PROJECT_DIR}/build.log" errs REGEX "error|Error")
  list(JOIN errs "\n  " errs)
  message(FATAL_ERROR "run_unreal_tests: the build failed (${rc}). See ${PROJECT_DIR}/build.log\n  ${errs}")
endif()

# UnrealEditor-Cmd wants -ExecCmds="a b; c" with the quote AFTER the equals sign. execute_process
# quotes a whole argument, which Unreal reads as the one word before the first space. So each
# launch goes through a generated batch file that spells the command line out.
#
# The switches are ONE string in a NAMED parameter, never ARGN. ARGN is a list: it splits the
# string at the semicolon inside -ExecCmds (the "; Quit" is then lost and the editor never exits),
# and written back into a string it puts a semicolon between its elements (Unreal then reads
# "-nosound;-ReportExportPath=..." as one switch it does not know, and opens its own audio device).
function(bwa_launch name timeout out_rc log switches)
  set(bat "${PROJECT_DIR}/${name}.cmd")
  file(TO_NATIVE_PATH "${EDITOR}" exe)
  file(WRITE "${bat}" "@echo off\r\n\"${exe}\" \"${UPROJECT_NATIVE}\" ${switches}\r\nexit /b %ERRORLEVEL%\r\n")
  file(TO_NATIVE_PATH "${bat}" bat_native)
  execute_process(COMMAND cmd /c "${bat_native}" RESULT_VARIABLE rc OUTPUT_QUIET ERROR_QUIET TIMEOUT ${timeout})
  bwa_after_launch("the launch '${name}'" ${timeout} "${rc}" "${log}")
  set(${out_rc} "${rc}" PARENT_SCOPE)
endfunction()

# ---- 3. run ------------------------------------------------------------------------------------
set(REPORT "${PROJECT_DIR}/report")
set(LOG "${PROJECT_DIR}/automation.log")
file(REMOVE_RECURSE "${REPORT}")
file(REMOVE "${LOG}")
file(TO_NATIVE_PATH "${REPORT}" REPORT_NATIVE)
file(TO_NATIVE_PATH "${LOG}" LOG_NATIVE)
message(STATUS "run_unreal_tests: running the automation suite (the log is ${LOG})")
bwa_launch(run_automation ${AUTOMATION_TIMEOUT} rc "${LOG}"
  "-ExecCmds=\"Automation RunTests BwAudio; Quit\" -unattended -nopause -nosplash -NullRHI -nosound -ReportExportPath=\"${REPORT_NATIVE}\" -abslog=\"${LOG_NATIVE}\"")

# ---- 4. judge ----------------------------------------------------------------------------------
if(NOT EXISTS "${REPORT}/index.json")
  set(tail "")
  if(EXISTS "${LOG}")
    file(STRINGS "${LOG}" tail REGEX "Fatal|Critical error|Unhandled Exception|Assertion failed|RunTest\\(\\)")
    list(JOIN tail "\n  " tail)
  endif()
  message(FATAL_ERROR "run_unreal_tests: no automation report at ${REPORT}/index.json (editor exit ${rc}). The editor "
                      "crashed, or never reached the tests. See ${LOG}\n  ${tail}")
endif()
file(READ "${REPORT}/index.json" J)
# The report may start with a byte-order mark, which is not JSON: start at the first brace.
string(FIND "${J}" "{" brace)
string(SUBSTRING "${J}" ${brace} -1 J)
string(JSON n_failed GET "${J}" failed)
string(JSON n_notrun GET "${J}" notRun)
string(JSON n_ok GET "${J}" succeeded)
string(JSON n_warn GET "${J}" succeededWithWarnings)
string(JSON n_tests LENGTH "${J}" tests)
set(bad "")
if(n_tests GREATER 0)
  math(EXPR last "${n_tests} - 1")
  foreach(i RANGE ${last})
    string(JSON state GET "${J}" tests ${i} state)
    if(NOT state STREQUAL "Success")
      string(JSON path GET "${J}" tests ${i} fullTestPath)
      string(APPEND bad "\n  ${state}: ${path}")
      string(JSON n_entries LENGTH "${J}" tests ${i} entries)
      if(n_entries GREATER 0)
        math(EXPR last_entry "${n_entries} - 1")
        foreach(k RANGE ${last_entry})
          string(JSON type GET "${J}" tests ${i} entries ${k} event type)
          if(type STREQUAL "Error")
            string(JSON msg GET "${J}" tests ${i} entries ${k} event message)
            string(APPEND bad "\n      ${msg}")
          endif()
        endforeach()
      endif()
    endif()
  endforeach()
endif()
message(STATUS "run_unreal_tests: ${n_tests} tests: ${n_ok} passed, ${n_warn} passed with expected warnings, "
               "${n_failed} failed, ${n_notrun} not run (report: ${REPORT}/index.json)")
if(NOT bad STREQUAL "" OR n_failed GREATER 0 OR n_notrun GREATER 0)
  message(FATAL_ERROR "run_unreal_tests: FAILED${bad}\n  See ${LOG}")
endif()
if(n_tests LESS MIN_TESTS)
  message(FATAL_ERROR "run_unreal_tests: only ${n_tests} tests ran, and the floor is ${MIN_TESTS}. A run that "
                      "discovers fewer tests than exist is a failure, whatever the ones it found did.")
endif()

# Which plugins Unreal mounted, from its own log. BwAudio always. The companion and nDisplay only
# when the project file named them: they sit in the Plugins folder either way.
file(STRINGS "${LOG}" mounted REGEX "LogPluginManager: Mounting (Project|Engine) plugin (BwAudio|BwAudioNDisplay|nDisplay)$")
list(JOIN mounted "\n  " mounted_lines)
if(NOT mounted MATCHES "Mounting Project plugin BwAudio(;|$)")
  message(FATAL_ERROR "run_unreal_tests: the log does not show BwAudio being mounted, so the plugin check below has "
                      "nothing to read. See ${LOG}\n  ${mounted_lines}")
endif()
if(NDISPLAY)
  if(NOT mounted MATCHES "plugin BwAudioNDisplay" OR NOT mounted MATCHES "plugin nDisplay")
    message(FATAL_ERROR "run_unreal_tests: the project enabled the nDisplay companion and Unreal did not mount it. See ${LOG}\n  ${mounted_lines}")
  endif()
elseif(mounted MATCHES "plugin BwAudioNDisplay" OR mounted MATCHES "plugin nDisplay")
  message(FATAL_ERROR "run_unreal_tests: the project did not ask for the nDisplay companion, and Unreal mounted it:\n  ${mounted_lines}\n"
                      "  BwAudioNDisplay.uplugin must say \"EnabledByDefault\": false. Without it, installing a release "
                      "turns nDisplay on in every project.")
endif()
message(STATUS "run_unreal_tests: plugins mounted as the project asked")

# The probe reads these two as a level's rig would: loose files in the content folder. The
# automation run above wrote the audio fixtures. The layout's name has a space in it, and the
# probe gets it from -BwaLayout= only: see "THE PROBE AND THE COMMAND LINE" at the top.
set(CONTENT "${PROJECT_DIR}/Content/BwAudio")
set(PROBE_LAYOUT "probe layout.json")
function(bwa_probe_files)
  if(NOT EXISTS "${CONTENT}/bwa_test_long.wav")
    message(FATAL_ERROR "run_unreal_tests: the suite did not leave its fixtures in ${CONTENT}")
  endif()
  file(COPY_FILE "${CONTENT}/bwa_test_long.wav" "${CONTENT}/probe_click.wav")
  file(WRITE "${CONTENT}/${PROBE_LAYOUT}" "{\"speakers\":[{\"index\":0,\"position\":[1,1.5,1]},{\"index\":1,\"position\":[-1,1.5,1]},{\"index\":2,\"position\":[1,1.5,-1]},{\"index\":3,\"position\":[-1,1.5,-1]}]}")
  # The file the host project's ini names must stay missing, and an older run of this script
  # left its layout under another name.
  file(REMOVE "${CONTENT}/probe_missing.json" "${CONTENT}/probe_layout.json")
endfunction()

# The one "settings:" line a BwAudio Engine logs at start, which states every machine setting in
# effect with its source. It must hold each string in ARGN. This is where a -Bwa switch shows
# that it reached the plugin whole: a value cut at a space, or a switch Unreal never passed on,
# reads "[project]" here, or names another file.
function(bwa_check_settings who log)
  set(lines "")
  if(EXISTS "${log}")
    file(STRINGS "${log}" lines REGEX "\\[bw_audio\\] settings: ")
  endif()
  list(LENGTH lines n)
  string(REPLACE ";" "\n  " shown "${lines}")
  if(NOT n EQUAL 1)
    message(FATAL_ERROR "run_unreal_tests: ${who} logged ${n} settings lines, and it must log exactly one. See ${log}\n  ${shown}")
  endif()
  foreach(want IN LISTS ARGN)
    string(FIND "${lines}" "${want}" at)
    if(at EQUAL -1)
      message(FATAL_ERROR "run_unreal_tests: the settings line of ${who} does not hold \"${want}\", so a command-line override or "
                          "the project's ini did not arrive. See ${log}\n  ${shown}")
    endif()
  endforeach()
endfunction()

# How many lines of a log match a regular expression.
function(bwa_count_lines log regex out)
  set(lines "")
  if(EXISTS "${log}")
    file(STRINGS "${log}" lines REGEX "${regex}")
  endif()
  list(LENGTH lines n)
  set(${out} "${n}" PARENT_SCOPE)
endfunction()

function(bwa_probe_line log out)
  set(line "")
  if(EXISTS "${log}")
    file(STRINGS "${log}" lines REGEX "BWA_PROBE ")
    list(LENGTH lines n)
    if(n GREATER 0)
      list(GET lines 0 line)
    endif()
  endif()
  set(${out} "${line}" PARENT_SCOPE)
endfunction()

# Exactly one "registration:" line in a node's log, naming the nDisplay root actor as the Room
# Origin and holding `tail`. file(STRINGS) escapes the semicolon each line has, so the list length
# is the line count.
function(bwa_check_registration who log tail)
  set(lines "")
  if(EXISTS "${log}")
    file(STRINGS "${log}" lines REGEX "\\[bw_audio\\] registration: ")
  endif()
  list(LENGTH lines n)
  string(REPLACE ";" "\n  " shown "${lines}")
  if(NOT n EQUAL 1)
    message(FATAL_ERROR "run_unreal_tests: ${who} logged ${n} registration lines, and it must log exactly one, after nDisplay "
                        "named its root actor. See ${log}\n  ${shown}")
  endif()
  string(FIND "${lines}" "registration: Room Origin 'DisplayClusterRootActor" at_origin)
  string(FIND "${lines}" "${tail}" at_tail)
  if(at_origin EQUAL -1 OR at_tail EQUAL -1)
    message(FATAL_ERROR "run_unreal_tests: the registration line of ${who} does not name the nDisplay root actor as the Room "
                        "Origin, or lacks '${tail}'. See ${log}\n  ${shown}")
  endif()
endfunction()

# A game process is launched here WITHOUT -nosound, as a user launches one. The plugin must have
# turned Unreal's own audio off itself (UBwaSettings::bTurnOffUnrealAudio, BwAudioModule.cpp),
# and in time. Both lines are required: the plugin's own says it acted, and Unreal's says its audio
# start-up then failed, which is the intended outcome. Unreal's "Initialized" line, or the
# plugin's own warning that a device is open, is the opposite one. This check is what notices an
# Unreal version that reads the audio module name earlier, or no longer has the console variable.
#
# PROBE_EXTRA_ARGS adds switches to the probe launches. It exists to see a check fail:
# -DPROBE_EXTRA_ARGS=-DeterministicAudio makes Unreal take its offline renderer whatever the
# plugin set, so its audio comes up (with no hardware device) and the run must go red. And
# -DPROBE_EXTRA_ARGS=-BwaLayout=other.json contradicts the -BwaLayout= this script passes, which
# the plugin refuses, so no engine starts and the cluster probe must go red.
function(bwa_check_unreal_audio_off who log)
  set(acted "")
  set(off "")
  set(on "")
  if(EXISTS "${log}")
    file(STRINGS "${log}" acted REGEX "\\[bw_audio\\] Unreal's own audio is turned off in this process")
    file(STRINGS "${log}" off REGEX "Audio Device Manager Initialization Failed!")
    file(STRINGS "${log}" on REGEX "Audio Device Manager Initialized|Unreal's own audio device is open too")
  endif()
  if(acted STREQUAL "" OR off STREQUAL "" OR NOT on STREQUAL "")
    string(REPLACE ";" "\n  " shown "${acted};${off};${on}")
    message(FATAL_ERROR "run_unreal_tests: ${who} was launched without -nosound, and the plugin did not keep Unreal's own audio "
                        "off. See ${log}\n  ${shown}")
  endif()
endfunction()
if(NOT DEFINED PROBE_EXTRA_ARGS)
  set(PROBE_EXTRA_ARGS "")
endif()

# ---- 5. a real nDisplay cluster, two nodes on this machine --------------------------------------
if(NDISPLAY AND CLUSTER_PROBE)
  # The configuration is the engine's own single-node example with a second node added. Nothing
  # of it is rendered to a screen: both nodes run -RenderOffscreen.
  set(example "${UNREAL_ROOT}/Engine/Plugins/VirtualProduction/TextureShare/Content/nDisplay/BP_nDisplayTest.ndisplay")
  if(NOT EXISTS "${example}")
    message(FATAL_ERROR "run_unreal_tests: the nDisplay example configuration the cluster probe starts from is not in this "
                        "engine (${example}). Pass -DCLUSTER_PROBE=OFF to skip the probe, and say so in the report.")
  endif()
  bwa_probe_files()
  file(READ "${example}" cfg)
  string(FIND "${cfg}" "{" brace)
  string(SUBSTRING "${cfg}" ${brace} -1 cfg)
  string(JSON primary GET "${cfg}" nDisplay cluster primaryNode id)
  string(JSON node GET "${cfg}" nDisplay cluster nodes ${primary})
  string(JSON cfg SET "${cfg}" nDisplay cluster nodes BwaSecondary "${node}")
  set(CFG "${PROJECT_DIR}/probe.ndisplay")
  file(WRITE "${CFG}" "${cfg}")
  file(TO_NATIVE_PATH "${CFG}" CFG_NATIVE)
  file(TO_NATIVE_PATH "${EDITOR}" exe)
  set(engine_ini "-ini:Engine:[/Script/Engine.Engine]:GameEngine=/Script/DisplayCluster.DisplayClusterGameEngine,[/Script/Engine.Engine]:GameViewportClientClassName=/Script/DisplayCluster.DisplayClusterViewportClient")

  # One launch of the two nodes. `tag` names its files: <tag>-<node>.cmd and <tag>-<node>.log.
  # Each node gets its own extra switches, so the two launches can quote a value in the two ways
  # a launch script does. The results come back as PLOG and SLOG (the two logs) and RCS.
  function(bwa_launch_cluster tag primary_args secondary_args)
    set(cmds "")
    foreach(n ${primary} BwaSecondary)
      set(extra "${secondary_args}")
      if(n STREQUAL primary)
        set(extra "${primary_args}")
      endif()
      file(REMOVE "${PROJECT_DIR}/${tag}-${n}.log")
      file(TO_NATIVE_PATH "${PROJECT_DIR}/${tag}-${n}.log" nlog)
      file(WRITE "${PROJECT_DIR}/${tag}-${n}.cmd" "@echo off\r\n\"${exe}\" \"${UPROJECT_NATIVE}\" /Engine/Maps/Entry -game -dc_cluster -dc_cfg=\"${CFG_NATIVE}\" -dc_node=${n} -HostProbe -HostProbeLinger=25 ${extra} ${PROBE_EXTRA_ARGS} -RenderOffscreen -unattended -nosplash -nopause -abslog=\"${nlog}\" ${engine_ini}\r\n")
      file(TO_NATIVE_PATH "${PROJECT_DIR}/${tag}-${n}.cmd" nbat)
      list(APPEND cmds COMMAND cmd /c "${nbat}")
    endforeach()
    # Two COMMANDs run concurrently. The primary waits for the secondary to join, so they must.
    execute_process(${cmds} RESULTS_VARIABLE rcs OUTPUT_QUIET ERROR_QUIET TIMEOUT ${CLUSTER_TIMEOUT})
    bwa_after_launch("the cluster launch '${tag}'" ${CLUSTER_TIMEOUT} "${rcs}" "${PROJECT_DIR}/${tag}-${primary}.log and ${PROJECT_DIR}/${tag}-BwaSecondary.log")
    set(PLOG "${PROJECT_DIR}/${tag}-${primary}.log" PARENT_SCOPE)
    set(SLOG "${PROJECT_DIR}/${tag}-BwaSecondary.log" PARENT_SCOPE)
    set(RCS "${rcs}" PARENT_SCOPE)
  endfunction()

  # ---- 5a. who owns audio -----------------------------------------------------------------------
  message(STATUS "run_unreal_tests: launching a two-node nDisplay cluster (primary '${primary}', secondary 'BwaSecondary')")
  # The same override, quoted the Unreal way on one node and as one whole argument on the other.
  bwa_launch_cluster(cluster "-BwaLayout=\"${PROBE_LAYOUT}\"" "\"-BwaLayout=${PROBE_LAYOUT}\"")
  bwa_probe_line("${PLOG}" p)
  bwa_probe_line("${SLOG}" s)
  message(STATUS "run_unreal_tests: primary:   ${p}")
  message(STATUS "run_unreal_tests: secondary: ${s}")
  # channels=4 is the layout the command line named. The ini's own layout does not exist, and the
  # array profile refuses to start without one, so ready=1 alone already needs the override.
  if(NOT p MATCHES "decided=1 owns=1 ready=1 fallback=0 backend=null channels=4 playing=1" OR NOT p MATCHES "origin=DisplayClusterRootActor"
     OR NOT p MATCHES "listener=DisplayClusterCameraComponent")
    message(FATAL_ERROR "run_unreal_tests: the PRIMARY node did not come up as the audio owner on the nDisplay frame, on the layout "
                        "-BwaLayout= names (exit codes ${RCS}). See ${PLOG}")
  endif()
  if(NOT s MATCHES "decided=1 owns=0 ready=0 fallback=0 backend=none" OR NOT s MATCHES "origin=DisplayClusterRootActor")
    message(FATAL_ERROR "run_unreal_tests: the SECONDARY node is not inert (exit codes ${RCS}). See ${SLOG}")
  endif()
  # Every node logs the settings line, the ones without audio included, so both ways of quoting
  # are judged. "[project]" on the sink is the host project's ini, read in a game process.
  set(layout_from_cmdline "layout='${PROBE_LAYOUT}' [command line]")
  bwa_check_settings("the PRIMARY node" "${PLOG}" "profile=Cave [project]" "sink=Null [project]" "${layout_from_cmdline}")
  bwa_check_settings("the SECONDARY node" "${SLOG}" "sink=Null [project]" "${layout_from_cmdline}")
  # The probe's level holds no root actor, so nDisplay spawns one in StartScene, after every
  # BeginPlay: the case in which the engine comes up before the stage exists. Each node must log
  # its registration ONCE, with the stage in it. A line that says "no Room Origin", or a second
  # line that corrects the first, is a registration made from a guess.
  bwa_check_registration("the PRIMARY node" "${PLOG}" "; listener 'DisplayClusterRootActor")
  bwa_check_registration("the SECONDARY node" "${SLOG}" "; no listener is fed on this node")
  bwa_check_unreal_audio_off("the PRIMARY node" "${PLOG}")
  bwa_check_unreal_audio_off("the SECONDARY node" "${SLOG}")
  bwa_count_lines("${PLOG}" "DESK FALLBACK" n_fallback)
  if(NOT n_fallback EQUAL 0)
    message(FATAL_ERROR "run_unreal_tests: the PRIMARY node took the desk fallback, and nothing allowed it on a cluster node. See ${PLOG}")
  endif()
  message(STATUS "run_unreal_tests: the cluster probe passed: one owner, one inert node, both on the stage's frame, one registration "
                 "line each, the layout from the command line on both, and no Unreal audio device although neither was launched "
                 "with -nosound")

  # ---- 5b. a cluster rehearsal at a desk --------------------------------------------------------
  # The same cluster as a developer rehearses it on a workstation. The primary's device is an ASIO
  # device that cannot exist, which is what a rig's device is at a desk, and -BwaDeskFallback is
  # the opt-in. bwa_device_present reads the driver list and opens nothing. The fallback is the
  # ini's: Binaural on the offline sink. -HostProbeTracked turns Feed Listener off, as a rig level
  # has it, so the listener must come from the cluster's view origin and not from the tracker.
  message(STATUS "run_unreal_tests: launching the same cluster as a rehearsal (-BwaDeskFallback)")
  set(rehearsal "-HostProbeTracked -BwaSink=Asio \"-BwaDevice=bwa probe no such device\" -BwaDeskFallback -BwaLayout=\"${PROBE_LAYOUT}\"")
  bwa_launch_cluster(rehearsal "${rehearsal}" "${rehearsal}")
  bwa_probe_line("${PLOG}" p)
  bwa_probe_line("${SLOG}" s)
  message(STATUS "run_unreal_tests: primary:   ${p}")
  message(STATUS "run_unreal_tests: secondary: ${s}")
  if(NOT p MATCHES "decided=1 owns=1 ready=1 fallback=1 backend=null" OR NOT p MATCHES "playing=1" OR NOT p MATCHES "origin=DisplayClusterRootActor"
     OR NOT p MATCHES "listener=DisplayClusterCameraComponent")
    message(FATAL_ERROR "run_unreal_tests: the PRIMARY node of the rehearsal did not take the desk fallback with the cluster's view "
                        "origin as its listener (exit codes ${RCS}). See ${PLOG}")
  endif()
  if(NOT s MATCHES "decided=1 owns=0 ready=0 fallback=0 backend=none")
    message(FATAL_ERROR "run_unreal_tests: the SECONDARY node of the rehearsal is not inert (exit codes ${RCS}). See ${SLOG}")
  endif()
  bwa_check_settings("the PRIMARY node of the rehearsal" "${PLOG}" "sink=Asio [command line]" "device='bwa probe no such device' [command line]"
                     "fallback on a cluster node=allowed [command line]" "${layout_from_cmdline}")
  # ONE loud line on the owner, which says it is a rehearsal and what allowed it. None elsewhere.
  bwa_count_lines("${PLOG}" "DESK FALLBACK: the primary device is not on this machine.*This is a CLUSTER REHEARSAL.*-BwaDeskFallback on the command line" n_loud)
  bwa_count_lines("${PLOG}" "DESK FALLBACK: the primary device" n_any)
  bwa_count_lines("${PLOG}" "DESK FALLBACK: Feed Listener is off, but the tracker is not connected on the fallback" n_tracker)
  bwa_count_lines("${SLOG}" "DESK FALLBACK" n_secondary)
  if(NOT n_loud EQUAL 1 OR NOT n_any EQUAL 1 OR NOT n_tracker EQUAL 1 OR NOT n_secondary EQUAL 0)
    message(FATAL_ERROR "run_unreal_tests: the rehearsal's log lines are wrong: ${n_loud} rehearsal line(s) of ${n_any} DESK FALLBACK "
                        "line(s) on the primary (want 1 of 1), ${n_tracker} tracker line(s) there (want 1), ${n_secondary} on the "
                        "secondary (want 0). See ${PLOG} and ${SLOG}")
  endif()
  bwa_check_registration("the PRIMARY node of the rehearsal" "${PLOG}" "; listener 'DisplayClusterRootActor")
  bwa_check_registration("the SECONDARY node of the rehearsal" "${SLOG}" "; no listener is fed on this node")
  bwa_check_unreal_audio_off("the PRIMARY node of the rehearsal" "${PLOG}")
  bwa_check_unreal_audio_off("the SECONDARY node of the rehearsal" "${SLOG}")
  message(STATUS "run_unreal_tests: the cluster rehearsal passed: the owner on the desk fallback with one loud line and the view "
                 "origin as its listener, the other node inert")
endif()

# ---- 6. a packaged build -----------------------------------------------------------------------
if(PACKAGE)
  if(NOT EXISTS "${RUN_UAT}")
    message(FATAL_ERROR "run_unreal_tests: '${RUN_UAT}' does not exist")
  endif()
  bwa_probe_files()
  set(STAGE "${PROJECT_DIR}/Staged")
  file(REMOVE_RECURSE "${STAGE}")
  file(TO_NATIVE_PATH "${STAGE}" STAGE_NATIVE)
  message(STATUS "run_unreal_tests: cooking and staging the game (the log is ${PROJECT_DIR}/package.log)")
  execute_process(
    COMMAND "${RUN_UAT}" BuildCookRun "-project=${UPROJECT_NATIVE}" -platform=Win64 -clientconfig=Development
            -build -cook -stage -pak -noP4 -utf8output -unattended -map=/Engine/Maps/Entry
            "-ubtargs=-NoHotReloadFromIDE" "-stagingdirectory=${STAGE_NATIVE}"
    RESULT_VARIABLE rc OUTPUT_FILE "${PROJECT_DIR}/package.log" ERROR_FILE "${PROJECT_DIR}/package.log" TIMEOUT 5400)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "run_unreal_tests: BuildCookRun failed (${rc}). See ${PROJECT_DIR}/package.log")
  endif()
  set(GAME "${STAGE}/Windows/BwaTestHost.exe")
  foreach(f "${GAME}" "${STAGE}/Windows/BwaTestHost/Plugins/BwAudio/Binaries/ThirdParty/BwAudioLibrary/Win64/bw_audio.dll"
            "${STAGE}/Windows/BwaTestHost/Content/BwAudio/${PROBE_LAYOUT}"
            "${STAGE}/Windows/BwaTestHost/Content/BwAudio/probe_click.wav")
    if(NOT EXISTS "${f}")
      message(FATAL_ERROR "run_unreal_tests: the staged build is missing ${f}")
    endif()
  endforeach()
  file(REMOVE "${PROJECT_DIR}/packaged.log")
  file(TO_NATIVE_PATH "${PROJECT_DIR}/packaged.log" plog)
  # No -nosound here either: the plugin turns Unreal's audio off, and the check below requires it.
  # The layout comes from the command line here too. CMake quotes an argument that has a space as
  # one whole argument, "-BwaLayout=probe layout.json", which is the form a shortcut or a shell
  # gives. The machine settings come from the ini that was cooked into the package.
  execute_process(COMMAND "${GAME}" -HostProbe "-BwaLayout=${PROBE_LAYOUT}" ${PROBE_EXTRA_ARGS} -NullRHI -unattended -nosplash "-abslog=${plog}"
                  RESULT_VARIABLE rc OUTPUT_QUIET ERROR_QUIET TIMEOUT 300)
  # The staged executable is a bootstrap that starts the game under Binaries/Win64.
  bwa_after_launch("the packaged game" 300 "${rc}" "${PROJECT_DIR}/packaged.log")
  bwa_check_unreal_audio_off("the packaged game" "${PROJECT_DIR}/packaged.log")
  bwa_probe_line("${PROJECT_DIR}/packaged.log" g)
  message(STATUS "run_unreal_tests: packaged: ${g}")
  if(NOT g MATCHES "decided=1 owns=1 ready=1 fallback=0 backend=null channels=4 playing=1")
    message(FATAL_ERROR "run_unreal_tests: the packaged game did not start the engine on its loose layout and clip (exit ${rc}). "
                        "See ${PROJECT_DIR}/packaged.log")
  endif()
  bwa_check_settings("the packaged game" "${PROJECT_DIR}/packaged.log" "profile=Cave [project]" "sink=Null [project]" "layout='${PROBE_LAYOUT}' [command line]")
  message(STATUS "run_unreal_tests: the packaged probe passed")
endif()

message(STATUS "run_unreal_tests: PASSED")
