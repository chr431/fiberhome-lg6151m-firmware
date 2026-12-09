"""The real-time contracts, with the real binaries.

The service plane promises times: a supervised service is back within five
seconds of a kill -9, the health plane reads a stopped service within a
second, a fact is published within a second of its SET, the log daemon flags
a full disk within two. A loop tier may not assert on the wall clock
(test-discipline R3), and these scenarios wait for the product's own timers -
a key held four seconds, a socket idle five - so they are the `contracts`
tier: their own job, judged against a guard band.

A guard band, because a shared runner is not the product. Each measurement is
printed on a MEASURE line; what fails the job is the contract times the band -
1.5 by default, 3 on CI, where a one-second contract passed at 1015 ms and
failed at 1572 ms on the same code and reddened `main` (2026-11-27). The band
says how far a loaded runner may be trusted and nothing more: the contract's
own number is the nightly run's and the boot audit's to judge.
"""
from __future__ import annotations

import math
import os
import unittest

from _p2_host import build, scenarios

BAND = float(os.environ.get("V5_CONTRACT_BAND", "1.5"))


class P2Contracts(unittest.TestCase):
    data: dict = {}

    @classmethod
    def setUpClass(cls) -> None:
        bin_dir = build()
        cls.data = scenarios(bin_dir, "realtime")
        # The four contracts below are measured by scenarios that are
        # otherwise the loop's: they run here too, three seconds in all.
        cls.data.update(scenarios(bin_dir, "deterministic"))

    def scenario(self, name: str) -> dict:
        data = self.data.get(name) or {}
        self.assertNotIn("error", data, "scenario %s failed: %s" % (name, data.get("error")))
        return data

    def within(self, measured: float, contract_ms: float, what: str) -> None:
        """A time the product promises, against the band; the measurement kept."""
        print("MEASURE %-34s %6.0f ms  (contract %5d ms, band %.1fx allows %5d)"
              % (what, measured, contract_ms, BAND, contract_ms * BAND))
        self.assertLessEqual(
            measured, contract_ms * BAND,
            "%s took %.0f ms; the contract is %d ms and the band allows %.0f"
            % (what, measured, contract_ms, contract_ms * BAND))

    # ------------------------------------------------------- the promised times

    def test_a_fact_is_published_within_a_second_of_its_set(self) -> None:
        state = self.scenario("state")
        self.assertTrue(state["publish_ok"])
        self.within(state["publish_ms"], 1000, "state publish after SET")

    def test_a_killed_service_is_back_within_five_seconds(self) -> None:
        data = self.scenario("super")
        self.assertTrue(data["respawn_ok"])
        self.within(data["respawn_ms"], 5000, "respawn after kill -9")

    def test_a_killed_supervisor_is_back_within_five_seconds(self) -> None:
        data = self.scenario("super")
        self.assertTrue(data["super_kill_restart_ok"])
        self.within(data["super_kill_restart_ms"], 5000, "supervisor restart after kill -9")

    def test_a_stopped_service_is_read_down_within_a_second(self) -> None:
        data = self.scenario("health")
        self.assertTrue(data["detect_ok"])
        self.within(data["detect_ms"], 1000, "health detection of a stop")

    def test_a_full_disk_is_flagged_within_two_seconds(self) -> None:
        data = self.scenario("logd")
        self.assertTrue(data["alert_ok"])
        self.assertEqual(data["alert_event"], "disk_low")
        self.assertTrue(data["alert_in_log"],
                        "the alert must also be in messages.log, not only in /run")
        self.within(data["alert_ms"], 2000, "logd disk alert")

    # --------------------------------------------- the timers behind the verdicts

    def test_the_snapshot_is_reparsed_on_change_and_not_on_an_idle_bus(self) -> None:
        """ADR-0033: the snapshot re-parse is generation-gated.

        The idle bus must not be re-parsed (cycles advance, parses do not),
        the roster must not walk for a registry with no due process rows past
        its seed pass, a changed fact must still reach the verdict, and a dead
        state plane must unknown its facts at once with the reason in the
        detail. The plane has to be ticking for any of that to mean
        something: twenty cycles in three seconds is its cadence, less the
        band's share for a loaded runner.
        """
        data = self.scenario("health_generation")
        self.assertTrue(data["gate_ready"])
        print("MEASURE %-34s %6d cycles in 3 s (at least %d behind the band)"
              % ("health plane cadence", data["idle_cycles"], math.ceil(20 / BAND)))
        self.assertLessEqual(
            data["idle_parses"], 1,
            "idle bus re-parsed " + str(data["idle_parses"]) + " times in 3 s")
        self.assertGreaterEqual(
            data["idle_cycles"], math.ceil(20 / BAND),
            "only " + str(data["idle_cycles"]) + " cycles in 3 s; the plane is not ticking")
        self.assertEqual(
            data["roster_scans"], 1,
            "roster walked " + str(data["roster_scans"]) + " times with no process rows due")
        self.assertTrue(data["change_detected"], "a changed fact must reach the verdict")
        self.within(data["detect_ms"], 2500, "detection behind the generation gate")
        self.assertGreaterEqual(data["parses_after_change"], 1,
                                "a changed fact must cost a re-parse")
        self.assertTrue(data["dead_plane_unknown"],
                        "a dead state plane must unknown its fact rows")
        self.assertIn("not answering", data["dead_detail"],
                      "the unknown must name the dead plane: " + str(data["dead_detail"]))

    def test_a_hung_loop_gets_its_daemon_restarted(self) -> None:
        """2026-11-23: the row that could see the stopped loop asked for nothing.

        The GUI's poll loop stopped at 10:36:56 and `web.serve` said down at
        10:37:13 with no verb; the process row stayed green and the box ran
        without its GUI until a reboot two and a half hours later. The
        liveness row now carries the restart, and this is what bounds it: one
        restart per committed hang (the row staying down restarts nothing),
        again after a recovery, and not a third time on a spent budget.
        """
        data = self.scenario("health_liveness")
        self.assertTrue(data["row_ok_while_touched"], "the row was never ok while the loop turned")
        self.assertTrue(data["restarted_on_hang"], "the liveness row's verb did not restart the unit")
        self.within(data["restarted_in_ms"], 8000, "liveness restart after a hang")
        self.assertEqual(data["row_down_at_restart"], "down")
        self.assertEqual(data["process_row_at_restart"], "ok",
                         "the point of the row: the process was alive the whole time")
        self.assertTrue(data["other_untouched"], "the verb restarted a unit it does not name")
        self.assertTrue(data["cooldown_held"], "a row that stayed down restarted the unit again")
        self.assertEqual(data["row_still_down"], "down")
        self.assertTrue(data["recovered"])
        self.assertTrue(data["restarted_again_after_recovery"],
                        "a second hang after a recovery must fire the verb again")
        self.assertTrue(data["recovered_twice"])
        self.assertTrue(data["third_restart_refused"],
                        "the budget is two per hour; a third hang restarted the unit")
        self.assertEqual(data["third_row"]["verb"], "restart:svc_gui")
        self.assertTrue(data["third_row"]["verb_exhausted"]
                        or (data["third_row"]["budget"] or {}).get("exhausted"),
                        "a spent budget must be reported, not just obeyed: "
                        + str(data["third_row"]))
        self.assertEqual(data["ledger_down_rows"], 3,
                         "each committed hang is one ledger row")
        self.assertTrue(data["other_untouched_at_end"])
        # The evidence snapshot: the first serious row leaves the box as it
        # was - the stacks, the ring, the row that saw it - and the hangs
        # inside the gap leave nothing more.
        self.assertEqual(data["snapshots"], 1,
                         "one snapshot per gap, beside the ledger: " + str(data["snapshots"]))
        snap = data["snapshot"]
        self.assertTrue(snap.get("bounded"), "the snapshot outgrew its bound")
        self.assertTrue(snap.get("names_the_row"), "the snapshot does not say which row took it")
        self.assertTrue(snap.get("has_the_ring"), "the kernel ring it was given is not in it")
        self.assertTrue(snap.get("has_the_task_list"), "the task list is missing")
        self.assertEqual(data["ledger_snapshot_rows"], data["snapshots"],
                         "every snapshot is one ledger row")

    def test_a_stamp_from_a_clock_the_plane_never_saw_is_not_an_incident(self) -> None:
        """2026-11-23: every boot filed a false SEV2 for the statistics reader.

        The box boots at the epoch and the first NTP answer steps the clock by
        fifty-six years; an age: row read "wall clock now minus mtime", so a
        marker touched before the step read that old. stats.reader went down
        at every boot on record (seventeen of seventeen, +44 to +47 s), and on
        dev.21 each of those wrote an evidence snapshot; web.serve, which now carries the
        GUI's restart, was caught the same way in two of them. A host test
        cannot step the clock, so this is the rule's other side through the
        real daemon: a stamp the clock cannot have written is not an age.
        """
        data = self.scenario("health_age_clock")
        self.assertEqual(data["unreadable_value"], "unknown",
                         "a stamp from another clock read " + str(data["unreadable_value"]))
        self.assertIn("never saw", data["unreadable_detail"] or "",
                      "the row must say why it cannot judge: " + str(data["unreadable_detail"]))
        self.assertTrue(data["unit_ready"], "the venue never started its unit")
        self.assertTrue(data["unit_untouched_while_unreadable"],
                        "a stamp from another clock restarted the unit the verb names")
        self.assertEqual(data["rows_while_unreadable"], 0,
                         "an unreadable stamp is not a transition")
        self.assertEqual(data["snapshots_while_unreadable"], 0,
                         "an unreadable stamp filed an evidence snapshot")
        self.assertTrue(data["armed_by_a_touch"], "the first real touch did not arm the row")
        self.assertTrue(data["restart_after_a_real_touch"],
                        "armed, the row did not restart the unit on a silent producer")
        self.assertEqual(data["down_rows"], 1, "the one real hang is one ledger row")
        self.assertTrue(data["one_restart_only"], "a row that stayed down restarted again")
        self.assertEqual(data["snapshots"], 1,
                         "the real hang files one snapshot: " + str(data["snapshots"]))
        self.assertTrue(data["snapshot_names_the_row"])

    def test_a_restart_asks_first_and_replaces_the_unit_inside_its_grace(self) -> None:
        """The clock half of the 2026-11-25 resolver outage: a restart used to
        be a SIGKILL three seconds late. A unit that honours the term is
        replaced inside its grace; stop_timeout_ms is 3000 in this scenario."""
        data = self.scenario("super_workers")
        self.assertTrue(data["restart_asked_first"])
        self.within(data["restart_in_ms"], 2500, "restart of a unit that honours TERM")

    def test_netd_socket_lifetime(self) -> None:
        """The status socket answers and closes; a silent peer costs a deadline.

        Regression for the 2026-11-17 defect: a 'v5netd status' client sat in
        unix_stream_read_generic for good because the daemon kept the connection
        open after the reply, and nothing bounded the client's read. The two
        deadlines are the mechanism's own budget - CLIENT_IDLE_MS (5000) plus
        the poll cadence that checks it - with room for a loaded runner.
        """
        data = self.scenario("netd_socket")
        self.assertTrue(data["socket_ready"])
        self.assertEqual(data["ping_reply"], "OK\n")
        self.assertTrue(data["ping_eof"], "the daemon kept the connection open after the reply")
        self.assertTrue(data["framed"], "STATUS is not OK <len> + exactly len bytes")
        self.assertTrue(data["status_eof"])
        self.assertTrue(data["idle_closed"], "a silent connection was not closed")
        self.within(data["idle_ms"], 10000, "netd closes an idle client")
        self.assertTrue(data["concurrent_ok"])
        self.assertEqual(data["cli_rc"], 0)
        self.assertTrue(data["cli_json"], data.get("cli_stdout"))
        self.assertEqual(data["dead_rc"], 4, "a silent daemon must fail the CLI, not park it")
        self.assertIn("no reply", data["dead_stderr"])
        self.within(data["dead_ms"], 9000, "netd CLI gives up on a silent daemon")
        self.assertTrue(data["daemon_alive"])

    # ------------------------------------------------------------ the two keys

    def test_the_reset_key_held_ten_seconds_asks_for_the_defaults(self) -> None:
        """The Reset key end to end with the real binaries (ADR-0043).

        v5keyd reads KEY_RESTART from a pipe, v5reset stages and performs the
        request against a venue /data, v5state carries the facts. What must
        hold: a short press only acknowledges itself; a hold through the
        threshold asks for the defaults and removes nothing yet; a pending
        update refuses the request and the panel says so; a key that is down
        when the reader starts never fires until it is seen up.
        """
        data = self.scenario("reset_key")
        for key in (
                "start_facts",
                "short_ack", "short_counted", "short_returns", "short_no_marker",
                "hold_bar_shows", "armed", "marker_staged", "marker_by_key",
                "nothing_removed_yet", "released", "one_request",
                "refused_shown", "refused_no_marker", "refused_logged", "refused_ends",
                "press_after_refusal",
                "stuck_fact", "stuck_never_fires", "stuck_cleared",
                "works_after_release", "staged_after_release",
                "held_line", "released_line",
                "etc_emptied", "update_kept", "logs_kept", "marker_gone"):
            self.assertTrue(data.get(key), "the Reset key scenario: %s" % key)
        self.assertEqual(data.get("boot_rc"), 0)

    def test_the_power_key_held_four_seconds_shuts_the_box_down(self) -> None:
        """The POWER key end to end with the real binary (ADR-0044).

        v5keyd reads KEY_RESTART and KEY_POWER from two pipes and v5state
        carries the facts; the power tool is the venue's marker script. What
        must hold: a short press does nothing; a hold through the threshold
        runs the tool once and publishes power.state=off; --no-poweroff makes
        the hold harmless; the two keys do not fire each other; a key down at
        the start never fires; --no-power keeps the Reset key alone; a threshold
        at the PMIC's own cut (8 s) is refused; a key whose driver loads
        after the daemon is still picked up.
        """
        data = self.scenario("power_key")
        for key in (
                "start_facts",
                "short_returns_idle", "short_no_tool", "short_logged",
                "hold_shows", "off", "tool_ran_once", "tool_once_only", "held_line",
                "reset_untouched",
                "restarted_idle", "no_poweroff_harmless", "no_poweroff_no_tool",
                "no_poweroff_not_off", "no_poweroff_idle_again",
                "reset_hold_no_power", "reset_hold_is_reset", "power_press_no_reset",
                "stuck_fact", "stuck_never_fires", "stuck_cleared",
                "no_power_runs", "ceiling_refused",
                "late_not_yet", "late_found", "late_fact", "late_hold_shows"):
            self.assertTrue(data.get(key), "the POWER key scenario: %s" % key)

    def test_the_hardware_surface_daemons_run_their_scenarios(self) -> None:
        # The LED panel's cadence and the fan's hysteresis wait on real
        # timers; their decisions are test_hw_surface_c's C checks, and a
        # daemon that cannot run its scenario here is this test's failure.
        self.scenario("led")
        self.scenario("hwmon")


if __name__ == "__main__":
    unittest.main()
