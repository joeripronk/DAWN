# Testing

## Overview

The core purpose of DAWN is the processing of information relating to the
set of access points (AP) and clients (STA - meaning stations in 802.11
vernacular) that form the wi-fi network under DAWN's management.

The required data storage and processing capabilites are generally held in
the 'storage' part of DAWN's source code tree.  The remaining parts are
mainly for interfacing with resources of the AP environment that provide
updated information and allow DAWN to indicate to stations what they
should do next following processing of the latest data.  Specifically,
this means components such as iwinfo, ubus and uci that are commonly found
on an AP running an OpenWrt variant of Linux.

## Testing Approach

The principal focus of DAWN's test harness is on these storage and
processing components.  This is achieved by a build target named
`test_storage`, which compiles the storage and evaluation code together with
a harness (`src/test/test_storage.c`) that stubs the environment interaction
dependencies (ubus, iwinfo, uci, the logging and the network sockets).  The
resulting binary runs on the build host (e.g. a Linux desktop development
environment); it does not need a target AP or any of the OpenWrt libraries to
be present at link time, only their headers to compile.

The harness is driven by scenario scripts (`src/test/*.script`).  Each script
is a sequence of commands that configure a simulated network — APs, connected
stations, probes and DAWN's own configuration — then run the evaluation and
assert the outcome.  Commands report `PASS` / `FAIL`; a script that reaches
the end without a `FAIL` is considered passing.  `src/test/run_tests.sh` runs
every self-checking script and summarises the result.

A script uses commands such as:

    dawn <key>=<value> ...        set DAWN configuration (e.g. dawn kicking=1)
    ap bssid=<mac> freq=<f> ...   add an access point to the simulated network
    client client=<mac> bssid=<mac> freq=<f> ...   add a connected station
    probe bssid=<mac> client=<mac> signal=<db> freq=<f> ...   add a probe
    kick <bssid> <id>             run the kicking evaluation for one AP
    expect_btm <n>                assert n BSS transition requests were sent
    expect_client <mac> <bssid>   assert the station is associated to <bssid>

For example, a two-AP network where a station on AP1 can improve its RSSI by
steering to AP2 is expressed as:

    ap bssid=11:11:11:00:00:01 freq=5180 ssid=net neighbors=111111000002
    ap bssid=11:11:11:00:00:02 freq=5500 ssid=net neighbors=111111000001
    client client=c1:00:00:00:00:01 bssid=11:11:11:00:00:01 freq=5180
    probe bssid=11:11:11:00:00:01 client=c1:00:00:00:00:01 signal=-80 freq=5180
    probe bssid=11:11:11:00:00:02 client=c1:00:00:00:00:01 signal=-50 freq=5500
    kick 11:11:11:00:00:01 0
    expect_btm 1
    expect_client c1:00:00:00:00:01 11:11:11:00:00:02

The station is connected to AP1 with a weak signal but hears AP2 strongly, so
the kicking evaluation steers it to AP2: one BSS transition request is sent
and the station ends up associated to AP2.

Run the whole suite with:

    src/test/run_tests.sh <path to test_storage>

Add a new `.script` to cover a behaviour; `run_tests.sh` picks up every
self-checking script automatically.
	
## Types of Testing
Three main areas of testing are performed by the supplied test scripts:
* Data management: Ensuring data is stored correctly and soes not cause
buffer overruns, etc
* Algorithm functionality: Review the outcomes of evaluation for somple
and complex network data
* Scalability: Evaluate the ability of DAWN to sacle linearly to hundreds
and thousands of AP and STA

A number of scenarios are defined for each type of testing, along with
scripts to execute them.

### Data Management Scenarios
Data management scenarios excercise DAWN's internal data structures by
filling and emptying them to ensure no overflow conditions occur, and
where appropriate that sorting is applied correctly.  They are independent
of any functional testing, so each data structure is excercised alone in a
way that would never occur in real usage.

#### Test DM001: AP list
Fill, print, empty and print

#### Test DM002: Client list
Fill, print, empty and print

#### Test DM001: MAC list
Fill, print, empty and print

#### Test DM001: Hearing list
Fill, print, empty and print

### Algorithm Scenarios
Algorithm scenarios are used to ensure that DAWN creates the intended
outputs to manage which stations connect to APs.  They require more
intricate crafting of the scripted synthetic data to represent the input
to DAWN's evaluation algortithms to blend situation data with decision
metrics.

#### Test AL001: 2+2 Stable
Two AP with two stations connected to AP1, and will remain there.

#### Test AL002: 2+2 Cross
Two AP with two stations connected to AP1, both switching to AP2.

#### Test AL003: 2+1+1 Cross
Two AP with one station connected each, and will cross to the other.

#### Test AL003: Load balance
Three AP with 40 stations connected to AP1, all with same metrics.  DAWN
should balance load to other APs.


### Scalability Scenarios
Scalability scenarios explore how well DAWN can function in environments
with many APs and clients.  Using commodity equipment this might mean tens
of APs with a total of a thousand or so connected stations.  Subject to
use of appropriate hardware (eg small PC rather than SoC platform) there
is an aspiration for DAWN to be stable while managing hundreds of APs each
with tens of connected stations, allowing networks to support 10,000 or
more concurrent stations.

Scalability requires a number of design aspects to function together:
* Data storage scalability: To allow efficient use of memory the amount
required should be approximately linear, so simple networks on small
devices require small amounts of memory while more complex environments
can function on moderately scaled hardware.
* Algorithm scalability: Similar to memory usage, ensuring that
calculation times are more linear than exponential as numbers of APs and
stations grow.
* Algorithm efficiency: As well as being scaleable the processing of data
must fit within absolute limits to ensure that APs can keep up with the
rate of data arriving from the network.
