"""P2 service-plane tests, the deterministic half: the manifests, the C unit
suite, and the scenarios that finish in about a second.

Three layers. The first is pure Python and always runs. The second builds the
services on the host and runs their C unit suite over the image's own
manifests. The third starts the real daemons (tests/unit/p2_scenarios.py, tier
`deterministic`) and asserts what the scenarios measured: state and its
generation, the supervisor's respawn, reload and control, readiness as a gate,
the health plane's verdicts and ledger, the log daemon's rotation and schema,
the config tool's backup and restore, v5ctl, and the supervisor's console.

Nothing here asserts on the wall clock (test-discipline R3). The service
plane's times - a respawn within five seconds, a detection within one - are
the contracts tier's: test_p2_contracts.py.
"""
from __future__ import annotations

import subprocess
import unittest

from _p2_host import ROOT, build, scenarios, unit_suite


SCENARIOS = ("state", "super", "health", "health_verdict", "logd", "cfg", "ctl",
             "super_stdio", "super_workers", "health_self_attestation", "health_intake",
             "timed")


class P2ServiceTests(unittest.TestCase):
    data: dict = {}
    units: subprocess.CompletedProcess

    @classmethod
    def setUpClass(cls) -> None:
        bin_dir = build()
        cls.data = scenarios(bin_dir, "deterministic", only=SCENARIOS)
        cls.units = unit_suite(bin_dir)

    def scenario(self, name: str) -> dict:
        data = self.data.get(name) or {}
        self.assertNotIn("error", data, "scenario %s failed: %s" % (name, data.get("error")))
        return data

    def test_every_deterministic_scenario_ran(self) -> None:
        """A scenario with no test of its own still runs - `timed` is here for
        its errors - and one that raised is named once, by itself."""
        for name in SCENARIOS:
            self.scenario(name)

    def test_the_time_service_syncs_from_a_real_socket(self) -> None:
        # The scenario also asserts what it measured: the old test only said
        # the scenario raised nothing, and a stale gate fact made v5timed print
        # "bearer down" for eight seconds while the suite stayed green.
        timed = self.scenario("timed")
        self.assertEqual(timed.get("source"), "127.0.0.1")
        self.assertTrue(timed.get("synced"))
        self.assertTrue(timed.get("ok"))
        self.assertEqual(timed.get("rc"), 0)

    # ---------------------------------------------------------------- layer 1

    def test_service_manifests_fit_parser_limits(self) -> None:
        """Every shipped .svc must parse: v5manifest caps a value at 128 chars.

        The v2 image booted with v5health absent because its args value was
        302 chars and the parser rejected the file. This test reads the real
        manifests and fails on any value that the parser would refuse.
        """
        manifest_dir = ROOT / "rootfs" / "etc" / "v5" / "services"
        files = sorted(manifest_dir.glob("*.svc"))
        self.assertGreaterEqual(len(files), 3, "expected the three P2 manifests")
        specs: dict[str, dict[str, str]] = {}
        for path in files:
            spec: dict[str, str] = {}
            for raw in path.read_text(encoding="utf-8").splitlines():
                line = raw.split("#", 1)[0].strip()
                if not line or "=" not in line:
                    continue
                key, value = line.split("=", 1)
                key = key.strip()
                value = value.strip()
                self.assertNotIn(key, spec, path.name + ": duplicate key " + key)
                spec[key] = value
            name = spec.get("name")
            self.assertTrue(name, path.name + ": missing name")
            self.assertNotIn(name, specs, "duplicate service name " + name)
            specs[name] = spec
            self.assertTrue(spec.get("exec", "").startswith("/"), path.name + ": exec must be absolute")
            # The roster judges a manifest's cmdline against /proc exactly
            # (v5health). A script as the exec is run by its interpreter, and
            # /proc shows `/bin/sh <script>`: the unit never matched its own
            # row, which read down at every boot and failed every deploy's
            # audit (v5trial, measured on the box, 2026-12-02). A script unit
            # names the interpreter in exec and the script in args.
            target = ROOT / "rootfs" / spec["exec"].lstrip("/")
            if target.is_file():
                self.assertNotEqual(
                    target.read_bytes()[:2], b"#!",
                    path.name + ": exec is a script; the kernel puts its interpreter in "
                    "argv[0], so the unit never matches its own row. Name the interpreter "
                    "in exec and the script in args")
            for key in ("exec", "args", "probe", "depends"):
                if key not in spec:
                    continue
                self.assertLess(
                    len(spec[key]), 128,
                    path.name + ": " + key + " value is %d chars; the manifest parser "
                    "caps values at 128 (LG_PATH_MAX) and would reject the service" % len(spec[key]),
                )
            for token in (spec.get("args") or "").split():
                self.assertLess(len(token), 128, path.name + ": args token too long")
        for name in ("v5logd", "v5state", "v5health"):
            self.assertIn(name, specs)
        # Pinned whole: the judge's arguments are its own process row's
        # identity. The ring is handed over for the evidence snapshot a
        # SEV1/SEV2 row takes (2026-11-23); without it nothing is read. The
        # intake (2026-12-05) is where a crash is left for the ledger.
        self.assertEqual(specs["v5health"].get("args"),
                         "--incident-file /data/v5/incidents.tsv --kernel-ring /dev/kmsg "
                         "--intake /run/v5/incidents.intake")
        # The sink follows the ring only when it is told to, and feeds the one
        # intake the judge reads: a box that logs neither is what 2026-12-05
        # measured - an oops on day three left nothing at all to read.
        logd_args = (specs["v5logd"].get("args") or "").split()
        health_args = (specs["v5health"].get("args") or "").split()
        self.assertIn("--kmsg", logd_args)
        self.assertEqual(logd_args[logd_args.index("--kmsg") + 1], "/dev/kmsg")
        self.assertIn("--intake", logd_args)
        self.assertIn("--intake", health_args)
        self.assertEqual(logd_args[logd_args.index("--intake") + 1],
                         health_args[health_args.index("--intake") + 1])
        self.assertEqual(specs["v5state"].get("probe"), "socket:/run/v5/state.sock")
        self.assertGreaterEqual(len(specs), 3)

    def test_no_pattern_scan_process_lookup(self) -> None:
        """Process identity must come from /proc exact argv, never a pattern scan."""
        needles = ["pg" + "rep", "pid" + "of", "kill" + "all"]
        offenders = []
        for path in sorted((ROOT / "src").rglob("*")):
            if path.suffix not in {".c", ".h"}:
                continue
            text = path.read_text(encoding="utf-8", errors="replace")
            for needle in needles:
                if needle in text:
                    offenders.append(str(path.relative_to(ROOT)) + ": " + needle)
        for path in sorted((ROOT / "rootfs" / "etc").rglob("*")):
            if path.is_file():
                try:
                    text = path.read_text(encoding="utf-8", errors="replace")
                except OSError:
                    continue
                for needle in needles:
                    if needle in text:
                        offenders.append(str(path.relative_to(ROOT)) + ": " + needle)
        # The exact-argv lookup itself is p2_unit's (lg_proc_is_ancestor); what
        # a host cannot run is the absence of its alternative, and that is
        # forever: AGENTS.md section 7 - a substring is not an identity.
        self.assertEqual(offenders, [],  # v5t: invariant process identity comes from exact argv; a pattern scan is forbidden for good
                         "process identity must come from /proc exact argv")

    # ---------------------------------------------------------- layers 2 and 3

    def test_c_unit_suite(self) -> None:
        out = (self.units.stdout or "") + (self.units.stderr or "")
        self.assertEqual(self.units.returncode, 0, "C unit suite failed:\n" + out[-4000:])
        self.assertIn("0 failures", out, out[-4000:])

    def test_state_schema_and_migration(self) -> None:
        state = self.scenario("state")
        self.assertEqual(state["schema"], "v5.state.v1")
        self.assertEqual(sorted(state["sections"]), ["health", "modem", "network", "services", "wifi"])
        self.assertTrue(state["get_reply"].startswith("OK running"))
        self.assertTrue(state["dump_reply"].startswith("OK "))
        self.assertTrue(state["stats_ok"])
        self.assertEqual(state["publish_reply_prefix"], "OK")
        self.assertTrue(state["unknown_reply"].startswith("ERR"))
        self.assertEqual(state["migration_rc"], 0)
        self.assertEqual(state["migration_generation"], 42)
        self.assertEqual(state["migration_fact"], "v")

    def test_state_generation_counts_content(self) -> None:
        """ADR-0033: a re-SET of the stored value is not news.

        The health plane keys its snapshot re-parse off generation, and the
        idle bus is producers re-pushing unchanged facts every second - if a
        no-op SET moved the counter, the 4 Hz re-parse would never stop.
        """
        state = self.scenario("state")
        self.assertTrue(state["noop_set_reply"].startswith("OK "), state["noop_set_reply"])
        self.assertEqual(state["gen_noop"], state["gen_before"],
                         "no-op SET moved generation: " + str(state["gen_noop"]))
        self.assertNotEqual(state["gen_moved"], state["gen_noop"],
                            "changed SET did not move generation")

    def test_a_killed_service_is_respawned_and_stays_running(self) -> None:
        data = self.scenario("super")
        self.assertTrue(data["respawn_ok"])
        self.assertNotEqual(data["pid_before"], data["pid_after"])
        self.assertTrue(data["state_facts_settled"], "the bus never showed both services running")
        self.assertEqual(data["state_fact_dummy"], "running")
        self.assertEqual(data["state_fact_super"], "running")

    def test_a_killed_supervisor_takes_its_children_and_comes_back_alone(self) -> None:
        data = self.scenario("super")
        self.assertTrue(data["super_kill_children_gone"], "children outlived the supervisor")
        self.assertTrue(data["super_kill_restart_ok"])
        self.assertTrue(data["super_kill_no_duplicates"], "duplicate instances after supervisor restart")
        self.assertTrue(data["child_stderr_ok"],
                        "a service's stderr must reach the log sink with its unit name")

    def test_a_crash_is_named_kept_as_one_and_reported(self) -> None:
        """A unit that dies by a signal is a crash in the record, in the crash
        sink and in the incident ledger's intake.

        Until 2026-12-05 this was "crashy exited status=11" at info; on this
        kernel, which has no coredump support, that line was the only evidence
        the crash ever left.
        """
        data = self.scenario("super")
        self.assertTrue(data["deaths_recorded"], "the deaths never reached the log")
        self.assertTrue(data["crash_named_crit"], "a death by signal must be a crit, named")
        self.assertTrue(data["crash_in_critical"], "a crash must be kept in critical.log")
        self.assertTrue(data["crash_in_intake"], "a crash must reach the incident intake as SEV2")

    def test_a_failing_exit_and_a_failing_oneshot_get_their_levels(self) -> None:
        data = self.scenario("super")
        self.assertTrue(data["exit_is_error"], "a service that keeps failing exits as error")
        self.assertTrue(data["exit_in_important"], "an error exit belongs in important.log")
        self.assertTrue(data["oneshot_failure_is_warn"], "a failed oneshot is a warn")

    def test_child_output_is_read_for_what_it_says(self) -> None:
        """A line that says it failed is a warn whatever its producer thinks;
        a counter at zero is not a failure (the box, 2026-12-05: 330 real
        failures in three days spent their whole life as info)."""
        data = self.scenario("super")
        self.assertTrue(data["failed_text_is_warn"], "a line that says 'failed' is a warn")
        self.assertTrue(data["failed_text_in_important"])
        self.assertTrue(data["zero_counter_stays_info"], "'fail 0' is not a failure")
        self.assertTrue(data["zero_counter_not_important"])

    def test_the_supervisors_own_restart_is_recorded(self) -> None:
        """init respawns the supervisor and says nothing: the next instance is
        the only one that can say the last one died."""
        data = self.scenario("super")
        self.assertTrue(data["supervisor_restart_is_crit"])
        self.assertTrue(data["supervisor_restart_in_intake"])

    def test_readiness_gates_dependents(self) -> None:
        """ADR-0036: depends waits for the probe, not for the fork.

        The window is sampled every 50 ms while latebind sleeps before
        binding: the probed service must be observed RUNNING-but-unready,
        its dependent must never run beside that window, and must start
        after readiness - the guarantee `depends` used to claim falsely.
        """
        data = self.scenario("super")
        self.assertTrue(data["probe_saw_unready"],
                        "the probed service was never seen in its starting window")
        self.assertFalse(data["probe_violation"],
                         "a dependent ran beside an unready dependency")
        self.assertIsNotNone(data["probe_ready_at_ms"], "latebind never became ready")
        self.assertIsNotNone(data["probe_gate_at_ms"], "the dependent never started")
        # An order with the sampler's slack, not a duration: the dependent's
        # start is never read earlier than the dependency's readiness.
        self.assertGreaterEqual(data["probe_gate_at_ms"],  # v5t: clock-ok an order with a sampling slack
                                (data["probe_ready_at_ms"] or 0) - 250,
                                "the dependent started before its dependency was ready")
        self.assertEqual(data["state_fact_latebind_ready"], "1")

    def test_super_reload_and_control(self) -> None:
        data = self.scenario("super")
        self.assertTrue(data["reload_ok"], "SIGHUP did not start the new service")
        self.assertTrue(data["restart_reply"].startswith("OK"))
        self.assertTrue(data["restart_ok"])
        self.assertTrue(data["stop_reply"].startswith("OK"))
        self.assertTrue(data["stop_ok"])
        self.assertTrue(data["start_reply"].startswith("OK"))
        self.assertTrue(data["start_ok"])
        self.assertTrue(data["dummy2_fact_before"],
                        "a running service published no state fact")
        self.assertTrue(data["retired_ok"],
                        "a service removed from the roster kept its facts")

    def test_a_restart_asks_first_and_a_units_workers_go_with_it(self) -> None:
        """The 2026-11-25 resolver outage, in two parts.

        A restart was a SIGKILL three seconds late, because the request set
        the state plan() stops a unit from; and dnsmasq's forked TCP workers
        outlived the killed unit with its listening sockets, so the
        replacement could not bind. The scenario's unit has the same shape:
        a worker that keeps the unit's argv and ignores SIGTERM.
        """
        data = self.scenario("super_workers")
        self.assertTrue(data["worker_forked"], "the unit did not fork a worker")
        self.assertTrue(data["worker_is_the_units_child"],
                        "the second process with the unit's argv was not its child")
        self.assertTrue(data["restart_reply"].startswith("OK"))
        self.assertTrue(data["restart_asked_first"],
                        "the restart never asked the unit to stop")
        self.assertTrue(data["restart_never_killed"],
                        "a unit that honours SIGTERM was killed anyway")
        self.assertTrue(data["worker_gone_after_restart"],
                        "a worker outlived the unit it was forked from")
        self.assertIn("worker_gone_after_kill", data,
                      "the replacement never forked a worker to kill")
        self.assertTrue(data["worker_gone_after_kill"],
                        "a killed unit left its worker behind")
        self.assertTrue(data["loner_worker_survived"],
                        "a unit without kill_group changed behaviour")

    def test_health_detects_a_stopped_service_and_keeps_the_survivor(self) -> None:
        data = self.scenario("health")
        self.assertTrue(data["ready"])
        self.assertTrue(data["detect_ok"])
        self.assertEqual(data["svc_probe"]["value"], "down")
        self.assertIn("matches=0", data["svc_probe"]["detail"])
        # The row judges the unit's exact cmdline: the surviving unit still
        # reads one instance, and a down check folds the box to down. The
        # observer's own row is judged by test_health_self_attestation.
        self.assertEqual(data["svc_keep"]["value"], "ok")
        self.assertIn("matches=1", data["svc_keep"]["detail"])
        self.assertEqual(data["overall"], "down")
        self.assertEqual(data["overall_healthy"], "ok",
                         "an L3 row's unknown held the top signal")

    def test_a_refused_write_is_a_health_claim(self) -> None:
        """A3: the fact table's refusals used to be invisible to the plane."""
        data = self.scenario("health")
        self.assertTrue(data["rejected_seen"], "the table.rejected row never went down")
        self.assertEqual(data["rejected_row"]["value"], "down")
        self.assertIn("rejected=1", data["rejected_row"]["detail"])

    def test_health_ledger_and_budget(self) -> None:
        data = self.scenario("health")
        self.assertTrue(data["plane_started"], "no plane.started row: a start seeds")
        self.assertTrue(data["ledger_has_down"])
        self.assertGreaterEqual(data["ledger_lines"], 1)
        budget = data["svc_probe"]["budget"]
        self.assertEqual(budget["max"], 2)
        self.assertFalse(budget["exhausted"])

    def test_health_one_fact_one_verdict(self) -> None:
        """Regression for the 2026-11-17 verdict flap.

        The soak saw uplink.login alternate down/unknown with the same detail
        line and no ledger rows. Three separate defects had to be fixed for
        that to be possible; this test fails if any of them comes back.
        """
        data = self.scenario("health_verdict")
        self.assertTrue(data["down_from_failing_fact"], "a failing fact must read down")
        self.assertTrue(data["first_ledger_has_row"], "the down transition must be recorded")
        self.assertTrue(
            data["unknown_is_no_claim"],
            "a producer's own 'unknown' must read unknown, not down (saw "
            + str(data["unknown_wire_value"]) + ")")
        self.assertTrue(
            data["down_after_restart"],
            "a restart during a failing fact must commit down after the assembly "
            "window, not read unknown for ever (took "
            + str(data["down_after_restart_ms"]) + " ms)")
        self.assertTrue(data["absent_fact_is_unknown"], "a vanished fact reads unknown")

    def test_logd_guard_rotation_and_json_lines(self) -> None:
        data = self.scenario("logd")
        self.assertTrue(data["guard_reply"].startswith("ERR"))
        self.assertEqual(data["replies"], 120)
        self.assertTrue(data["rotated"], "bounded rotation did not create messages.log.1")
        self.assertLessEqual(data["sizes"]["current"], 4096 + 512)
        self.assertTrue(data["structured_line_ok"])
        self.assertTrue(data["schema_ok"], "a v5.log.v1 line carries schema/ts/pid")
        self.assertTrue(data["feat_ok"], "the sink must survive an over-long line")
        self.assertGreaterEqual(data["feat_truncated"], 1,
                                "an over-long line is counted, not silently dropped")
        self.assertTrue(data["important_warn"],
                        "warn lines are duplicated to important.log")
        self.assertTrue(data["important_info_absent"],
                        "info lines stay out of important.log")
        self.assertTrue(data["feat_error_kept"],
                        "the line after an over-long one is still recorded")
        self.assertNotEqual(data["absent_rc"], 0,
                            "logline without a sink still reports failure to the caller")
        self.assertTrue(data["spool_ok"],
                        "a line spooled while the sink was absent is recovered on start")
        self.assertGreaterEqual(data["spool_ingested"], 1)
        self.assertTrue(data["stats_ok"])

    def test_a_crash_record_does_not_share_the_window_with_warnings(self) -> None:
        """critical.log takes alert/crit/fatal and nothing else: a warn storm
        from a sick-but-running box must not be what pushes a crash out."""
        data = self.scenario("logd")
        self.assertTrue(data["critical_has_crit"])
        self.assertTrue(data["critical_not_in_important"])
        self.assertTrue(data["critical_counted"], "STATS must count the critical copies")

    def test_the_kernel_ring_is_followed_and_a_kernel_crash_kept_with_its_trace(self) -> None:
        """Until 2026-12-05 nothing wrote the ring after boot: 128 KiB, about
        twelve minutes. err and worse are kept as printed; a crash signature
        takes its trace with it, whose lines this kernel records at debug."""
        data = self.scenario("logd")
        for key in ("kmsg_ready", "kmsg_seen", "kmsg_err_kept", "kmsg_err_in_important",
                    "kmsg_chatter_dropped", "kmsg_trace_kept", "kmsg_trace_ctx",
                    "kmsg_record_lines", "kmsg_stats", "kmsg_intake",
                    "kmsg_cursor_written", "kmsg_cursor_respected", "kmsg_cursor_counted"):
            self.assertTrue(data[key], key)

    def test_the_sinks_keep_a_line_for_its_level_and_no_longer(self) -> None:
        """warn 7 days, error 14, alert/crit/fatal 30; a generation is left
        alone while nothing in it is past its band; a 1970 line is as old as
        the first real date after it."""
        data = self.scenario("logd")
        retain = data["retain"]
        for key in ("ready", "live_kept", "live_expired_gone", "gen1_split", "gen2_removed",
                    "fresh_untouched", "critical_split"):
            self.assertTrue(retain[key], key)
        self.assertEqual(retain["expired_counted"], 7)

    def test_a_crash_another_component_saw_reaches_the_incident_ledger(self) -> None:
        """The ledger is the one file an unattended soak is read from; until
        2026-12-05 it never heard of a daemon's crash, a kernel panic or an
        unclean boot. The intake is where those are left for it."""
        data = self.scenario("health_intake")
        for key in ("drained", "rows_well_formed", "crash_row", "panic_row", "storm_bounded",
                    "runtime_ingested", "nothing_read_twice", "not_rows_are_said",
                    "malformed_not_rows", "detail_kept", "plane_started"):
            self.assertTrue(data[key], key)

    def test_cfg_backup_restore_and_corruption(self) -> None:
        data = self.scenario("cfg")
        self.assertEqual(data["get"], "192.168.9.1")
        self.assertIn("version=1", data["validate"])
        self.assertTrue(data["backup_ok"])
        self.assertEqual(data["get_changed"], "10.0.0.1")
        self.assertEqual(data["get_broken"], "172.16.0.1")
        self.assertTrue(data["restore_ok"])
        self.assertEqual(data["get_restored"], "10.0.0.1")
        self.assertNotEqual(data["validate_corrupt_rc"], 0)
        self.assertTrue(data["restore_ok2"])
        self.assertEqual(data["get_after_corrupt_restore"], "10.0.0.1")

    def test_health_self_attestation_is_stable(self) -> None:
        """Regression for the runtime v5health self-restart loop.

        The judge's own row is an exact-cmdline observation of its manifest, so
        it reads ok when the manifest is what it was started with, and it stops
        reading ok the moment an undeclared argument appears: a row that counts
        argv[0] would call both runs healthy.
        """
        data = self.scenario("health_self_attestation")
        self.assertTrue(data["ok"], "v5health self-judgement regression: " + str(data))
        self.assertEqual(data["schema"], "v5.health.v2")
        self.assertEqual(data["service"].get("value"), "ok")
        self.assertIn("matches=1", data["service"].get("detail", ""))
        self.assertNotEqual(data.get("drift_value"), "ok",
                            "an undeclared argument still matched the unit: " + str(data))
        self.assertIn("matches=0", data.get("drift_detail", ""))
        self.assertEqual(data["restart_incidents"], [])

    def test_ctl_status_diag_and_logs(self) -> None:
        data = self.scenario("ctl")
        self.assertEqual(data["status_rc"], 0)
        self.assertIn("dummy", data["status_services"])
        self.assertEqual(data["diag_rc"], 0)
        self.assertTrue(data["diag_mentions_dummy"])
        self.assertEqual(data["logs_rc"], 0)
        self.assertGreaterEqual(data["logs_lines"], 1)
        self.assertEqual(data["tail_rc"], 0)
        self.assertEqual(len(data["tail_lines"]), 3)
        self.assertIn("line-299", data["tail_lines"][-1],
                      "the newest line of a dense tail must be printed")
        self.assertNotIn("line-000", data["tail_lines"][-1])
        self.assertIn("2026-11-22T12:00:", data["tail_lines"][-1],
                      "the producer ts must be shown, not -")
        self.assertTrue(data["restart_reply"].startswith("OK"))

    def test_a_service_cannot_write_to_the_supervisors_console(self) -> None:
        # Audit A5: the supervisor's stdio is the serial console under BusyBox
        # init, and a service that prints must not inherit it.
        data = self.scenario("super_stdio")
        self.assertFalse(data["marker_in_super_stdout"],
                         "the service's stdout reached the supervisor: " + data["super_log_tail"])


if __name__ == "__main__":
    unittest.main()
