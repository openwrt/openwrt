.. SPDX-License-Identifier: GPL-2.0-only

IPQ4019 ESS Ethernet LED offload
================================

The IPQ4019 Ethernet switch (ESS) supplies link and activity signals to
the LED controller. Put each LED under the LEDC. Its ``reg`` selects the
physical output and its ``trigger-sources`` phandle selects the fixed DSA
user port, for example ``<&swport4>``. Set ``#trigger-source-cells = <0>``
on that port. The LEDC binds once to the switch that owns the referenced
ports. OpenWrt UCI selects the matching interface through the ``netdev``
trigger's ``device_name``.

Supported rules
---------------

The switch supports ``link``, ``link_10``, ``link_100``, ``link_1000``,
``rx`` and ``tx``, including an empty rule set. Hardware offload requires
the trigger's default 50 ms interval. The switch blinks at 4 Hz for traffic.
Other interfaces, including another port of the same switch or ``br-lan``,
use software monitoring. Other intervals and unsupported flags also use
software. Direct (parallel) LEDs must be wired active-low to match the ESS
signal.

Read ``device_name`` and ``offloaded`` for an LED using the ``netdev``
trigger. For example, on a board with ``blue:lan1`` the following reports
the selected interface and whether ESS drives that LED (1 for hardware)::

    cd /sys/class/leds/blue:lan1
    cat device_name
    cat offloaded

After changing ``device_name`` manually, reapply a rule to make the 6.18
trigger recheck the port immediately. For example, ``cat rx`` followed by
writing the same value to ``rx`` preserves the rule. A name write alone
can leave ``offloaded`` showing the previous state.

Channel allocation
------------------

Ports 1–4 share three pattern banks. Port 5 has three banks of its own.
The backend shares an existing bank with identical rules or allocates the
first free bank in the port group. Each port still drives its own activity
signal. Changing the rules, switching to a timer or manual
brightness, or removing the LED releases its old route. A bank becomes
available when its last user leaves.

If all three banks hold other patterns, the LED uses software monitoring.
After a bank becomes available, rewriting a rule rechecks offload.
Bringing the selected interface up also rechecks it.
Timers use the LEDC's separate blink generators. See
`the shared driver guide <leds-ipq.rst#blinking-and-wi-fi>`_.
