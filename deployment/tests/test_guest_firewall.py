# SPDX-License-Identifier: GPL-3.0-or-later
"""The Android veth may only leave through Wi-Fi and nothing crosses the USB link.

The firewall functions are lifted out of runtime-prepare and run against a
small fake iptables that keeps its rule set in a JSON file. It enforces the
real tool's rules that matter here (chains must exist before they are
referenced; a chain can only be deleted when it is empty and unreferenced), and
the test then walks packets through the resulting FORWARD chain.
"""
from pathlib import Path
import json
import os
import re
import subprocess
import tempfile
import textwrap
import unittest

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "packaging/rootfs/usr/lib/remarkable-android/runtime-prepare"

FAKE_IPTABLES = r'''#!/usr/bin/env python3
import json, os, sys

BUILTIN = {
    "filter": ["INPUT", "FORWARD", "OUTPUT"],
    "nat": ["PREROUTING", "INPUT", "OUTPUT", "POSTROUTING"],
}
path = os.environ["RM_FAKE_IPTABLES_STATE"]
state = json.load(open(path))
args = sys.argv[1:]
table = "filter"
if args[:1] == ["-t"]:
    table, args = args[1], args[2:]
chains = state.setdefault(table, {})
for name in BUILTIN[table]:
    chains.setdefault(name, [])
command, chain, rest = args[0], args[1], args[2:]

def fail(message):
    sys.stderr.write("iptables: " + message + "\n")
    sys.exit(1)

def save():
    json.dump(state, open(path, "w"))

def referenced(name):
    return any(rule[rule.index("-j") + 1] == name
               for rules in chains.values() for rule in rules if "-j" in rule)

if command == "-N":
    if chain in chains:
        fail("Chain already exists.")
    chains[chain] = []
elif command == "-X":
    if chain not in chains:
        fail("No chain/target/match by that name.")
    if chains[chain]:
        fail("Directory not empty.")
    if referenced(chain):
        fail("Too many links.")
    del chains[chain]
elif command == "-F":
    if chain not in chains:
        fail("No chain/target/match by that name.")
    chains[chain] = []
elif command in ("-A", "-I"):
    if chain not in chains:
        fail("No chain/target/match by that name.")
    position = 0
    if command == "-I" and rest and rest[0].isdigit():
        position, rest = int(rest[0]) - 1, rest[1:]
    if "-j" in rest:
        target = rest[rest.index("-j") + 1]
        if target not in ("ACCEPT", "DROP", "MASQUERADE", "RETURN") and target not in chains:
            fail("No chain/target/match by that name.")
    if command == "-A":
        chains[chain].append(rest)
    else:
        chains[chain].insert(position, rest)
elif command in ("-D", "-C"):
    if chain not in chains:
        fail("No chain/target/match by that name.")
    if rest not in chains[chain]:
        fail("Bad rule (does a matching rule exist in that chain?).")
    if command == "-D":
        chains[chain].remove(rest)
else:
    fail("unsupported fake command " + command)
save()
'''


def interface_matches(pattern, name):
    if pattern.endswith("+"):
        return name.startswith(pattern[:-1])
    return pattern == name


def options_of(rule):
    options, index = {}, 0
    while index < len(rule):
        if rule[index] in ("-i", "-o", "-s", "-j", "--ctstate"):
            options[rule[index]] = rule[index + 1]
            index += 2
        else:
            index += 1
    return options


def verdict(chains, chain, packet):
    """Walk one packet through a chain; None means fall through to the policy."""
    for rule in chains.get(chain, []):
        options = options_of(rule)
        if "-i" in options and not interface_matches(options["-i"], packet["in"]):
            continue
        if "-o" in options and not interface_matches(options["-o"], packet["out"]):
            continue
        if "--ctstate" in options and packet["state"] not in options["--ctstate"].split(","):
            continue
        target = options["-j"]
        if target in ("ACCEPT", "DROP"):
            return target
        result = verdict(chains, target, packet)
        if result:
            return result
    return None


class GuestFirewall(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix="rm-guest-firewall-")
        self.addCleanup(self.directory.cleanup)
        root = Path(self.directory.name)
        (root / "bin").mkdir()
        fake = root / "bin/iptables"
        fake.write_text(FAKE_IPTABLES)
        fake.chmod(0o755)
        self.state = root / "state.json"
        self.state.write_text("{}")

        text = SCRIPT.read_text()
        parts = [
            re.search(r"^uplink_interface=.*$", text, re.M).group(0),
            re.search(r"^usb_link_interface=.*$", text, re.M).group(0),
            re.search(r"^firewall_chain=.*$", text, re.M).group(0),
        ]
        for name in ("configure_guest_firewall", "remove_legacy_guest_firewall",
                     "remove_guest_firewall"):
            parts.append(re.search(r"^%s\(\) \{\n.*?^\}\n" % name, text, re.M | re.S).group(0))
        self.driver = root / "driver.sh"
        self.driver.write_text(textwrap.dedent("""\
            set -euo pipefail
            host_interface=rm-android0
            RM_ANDROID_NETWORK=192.168.250.0/24
            """) + "\n".join(parts) + '\n"$@"\n')

    def run_function(self, name):
        environment = dict(os.environ)
        environment["PATH"] = str(Path(self.directory.name) / "bin") + ":" + environment["PATH"]
        environment["RM_FAKE_IPTABLES_STATE"] = str(self.state)
        done = subprocess.run(["bash", str(self.driver), name], env=environment,
                              capture_output=True, text=True, timeout=30)
        self.assertEqual(done.returncode, 0, done.stderr)

    def rules(self):
        return json.loads(self.state.read_text())

    def packet(self, source, destination, state="NEW"):
        return {"in": source, "out": destination, "state": state}

    def test_guest_leaves_only_through_wifi_and_nothing_crosses_usb(self):
        self.run_function("configure_guest_firewall")
        chains = self.rules()["filter"]
        # The user's computer on the USB link must be unreachable from every
        # app, and neither it nor the Wi-Fi LAN may route into the guest.
        expectations = [
            ("rm-android0", "wlan0", "NEW", "ACCEPT"),
            ("wlan0", "rm-android0", "ESTABLISHED", "ACCEPT"),
            ("wlan0", "rm-android0", "RELATED", "ACCEPT"),
            ("rm-android0", "usb0", "NEW", "DROP"),
            ("rm-android0", "usb0", "ESTABLISHED", "DROP"),
            ("usb0", "rm-android0", "NEW", "DROP"),
            ("usb0", "rm-android0", "ESTABLISHED", "DROP"),
            ("wlan0", "rm-android0", "NEW", "DROP"),
            ("rm-android0", "lo", "NEW", "DROP"),
            ("rm-android0", "eth0", "NEW", "DROP"),
            ("wlan0", "usb0", "NEW", "DROP"),
            ("usb0", "wlan0", "NEW", "DROP"),
        ]
        for source, destination, state, expected in expectations:
            with self.subTest(source=source, destination=destination, state=state):
                self.assertEqual(
                    verdict(chains, "FORWARD", self.packet(source, destination, state)),
                    expected)
        # Unrelated forwarding keeps the host policy.
        self.assertIsNone(verdict(chains, "FORWARD", self.packet("eth1", "wlan0")))

    def test_no_blanket_accept_and_drop_stays_last(self):
        self.run_function("configure_guest_firewall")
        state = self.rules()
        for rule in state["filter"]["FORWARD"]:
            self.assertEqual(options_of(rule)["-j"], "RM_ANDROID_FORWARD")
        self.assertEqual(state["filter"]["RM_ANDROID_FORWARD"][-1], ["-j", "DROP"])
        self.assertEqual(
            state["nat"]["POSTROUTING"],
            [["-s", "192.168.250.0/24", "-o", "wlan+", "-j", "MASQUERADE"]])

    def test_replaces_the_unrestricted_rules_of_earlier_builds_once(self):
        self.state.write_text(json.dumps({
            "filter": {"FORWARD": [
                ["-i", "rm-android0", "-j", "ACCEPT"],
                ["-o", "rm-android0", "-m", "conntrack", "--ctstate",
                 "RELATED,ESTABLISHED", "-j", "ACCEPT"]]},
            "nat": {"POSTROUTING": [["-s", "192.168.250.0/24", "-j", "MASQUERADE"]]},
        }))
        self.run_function("configure_guest_firewall")
        first = self.state.read_text()
        self.run_function("configure_guest_firewall")
        self.assertEqual(json.loads(first), self.rules(), "a second start must not add rules")
        chains = self.rules()["filter"]
        self.assertEqual(verdict(chains, "FORWARD", self.packet("rm-android0", "usb0")), "DROP")
        self.assertEqual(len(chains["FORWARD"]), 4)

    def test_stop_removes_every_rule_and_the_chain(self):
        self.run_function("configure_guest_firewall")
        self.run_function("remove_guest_firewall")
        state = self.rules()
        self.assertEqual(state["filter"]["FORWARD"], [])
        self.assertNotIn("RM_ANDROID_FORWARD", state["filter"])
        self.assertEqual(state["nat"]["POSTROUTING"], [])

    def test_stop_also_clears_legacy_rules_and_tolerates_a_clean_host(self):
        self.run_function("remove_guest_firewall")
        self.state.write_text(json.dumps({
            "filter": {"FORWARD": [["-i", "rm-android0", "-j", "ACCEPT"]]},
            "nat": {"POSTROUTING": [["-s", "192.168.250.0/24", "-j", "MASQUERADE"]]},
        }))
        self.run_function("remove_guest_firewall")
        state = self.rules()
        self.assertEqual(state["filter"]["FORWARD"], [])
        self.assertEqual(state["nat"]["POSTROUTING"], [])


if __name__ == "__main__":
    unittest.main()
