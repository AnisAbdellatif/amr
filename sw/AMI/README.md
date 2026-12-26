SPDX-License-Identifier: GPL-2.0-only
Copyright (C) 2023 - 2026 Advanced Micro Devices, Inc. All rights reserved.

# AMR Management Interface (AMI)

Refer to https://github.com/Xilinx/amr-docs for the Architecture and API descriptions.

# Overview

**NOTE:** Unless stated otherwise, this project uses the Linux kernel coding style.
See:

* https://www.kernel.org/doc/html/v4.10/process/coding-style.html
* https://www.kernel.org/doc/html/next/doc-guide/kernel-doc.html

## Supported cards
AMI works with Alveo V80 cards based on AMR and with those based on AVED. The driver finds out which one it is and shows
it as `amr` or `aved` in the file `base` of the PCI device, for example `/sys/bus/pci/devices/0000:c1:00.0/base`. The
API and `ami_tool` read this file; if it does not exist (older driver), they take the card for an AMR card.
Applications can call `ami_dev_get_base()`.

The driver, the API and `ami_tool` have the version 3.1.100, to tell them from version 3.1.0 of AMD.

On an AVED card:

* `cfgmem_flags_rd`, `cfgmem_flags_wr` and `pdi_program` are not supported and end with an error. In the API,
  `ami_prog_set_fpt_partition()`, `ami_prog_pdi()`, `ami_prog_pdi_apu()` and `ami_prog_pdi_rpu()` fail with `ENOTSUP`.
* `cfgmem_info` shows `N/A` (JSON: `null`) for the MD5 sum, the size of the PDI, the power-up load and the status.
* `device_boot` selects the partition and then does a hot reset, and `reload` leaves the other functions of the card alone.
* `cfgmem_program`, `cfgmem_fpt` and `cfgmem_copy` wait 10 s after the last write, because a reset right after it has left
  a card without an image it could boot. Ctrl-C takes effect after that.
* `cfgmem_program` without `-q` boots the new image and then compares the logic UUID of the card with the one in the
  `version.json` next to the image. If they differ, it ends with an error. An AMR card reports only 32 bits of its UUID,
  so there the command warns that it cannot check the image.
* The VFIO build of the API (`DRIVER_PROFILE=userspace`) does not support the card. Use the kernel driver.

**NOTE:** The support for both kinds of cards in one build has only been tested without a card so far.

## Building

AMI is built using standard Makefiles for the API and command line app. For the driver, a kernel Makefile is used.
To compile AMI yourself, run the following commands from the top level project directory.

When finished with the build process, you should be left with the following build artifacts:

* Kernel module (ami.ko)
* API shared library (libami.so)
* Command line application (ami_tool)

### Build script

The easiest way to build AMI is to use the `./scripts/build.sh` script which automates the process.
Try running `./scripts/build.sh -help` for usage and examples. **Note that this script must be run from the top-level
project directory.**

If you wish to build the source manually without using this script, see the build steps
described below (this is roughly the same procedure as that performed by the build script).

### 1. Driver

```
cd driver
make clean && make
```

After running the above commands, you should see a file **ami.ko** in the driver directory. This is the AMI kernel module.

### 2. API

```
cd api
make clean && make
```

This creates a build directory and generates a **libami.so** file which you can link your applications against to use the
AMI API. The public header files are located in **api/include**.

### 3. CLI App

This step **must** be performed after building the API as the application is linked against the AMI static library.

```
cd app
make clean && make
```

This creates a binary at **build/ami_tool** - this is the AMI command line application.
For usage you can run `./build/ami_tool --help`.

## Running

1. Follow the above build instructions to compile AMI.
2. Load the AMI kernel module.
   1. `sudo insmod ami.ko`
   2. Verify correct installation by looking at dmesg.
3. Build your application using the AMI API or run the provided command line tool.

## Installation

To build .deb/.rpm packages, use the provided `gen_pkg_xxx.py` script.

```
./scripts/gen_pkg_xxx.py
cd output/<timestamp>/
sudo apt install ./ami_xxx.deb
```

This script may be run from either the top-level project directory or the scripts directory itself. Note, however,
that the output directory (containing the built package) will be created in your current working directory.

The generated packages produce the following artifacts:

 * Driver source code at /usr/src/ami-\<version\>/driver
 * dkms config at /usr/src/ami-\<version\>
 * ami-check and ami-report at /usr/local/bin (see below)
 * Sensor logger at /usr/local/sbin/ami-logger (see below)
 * API header files at /usr/include/ami
 * ami_tool binary at /usr/local/bin
 * libami.so at /usr/local/lib

## Checking a card
Both scripts only read. They are in `tools` and also run from there without the driver package.

 * `sudo ami-check` tells whether the cards are up: every PCI function answers, the PCIe link has full speed, the
   management firmware is ready, and no sensor is above a limit. `--uuid <logic uuid>` also checks which image runs (AVED
   cards only). It exits with 1 if a check failed, so it can be used in scripts, e.g. after a flash or a reboot.
 * `sudo ami-report` collects versions, PCI state, partition table, sensors, the relevant part of the kernel log and the
   last logger events into `ami-report-<time>.tar.gz`. It leaves out the serial numbers and MAC addresses it knows of;
   look through the archive before you give it to others.

## Sensor logger
An optional service which logs the sensors of every card to CSV, one file per card and day, in `/var/log/v80`. Its
`events.log` there has the sensor alarms (warning, critical, fatal), when a card appears or goes away, and image changes. It needs
the kernel driver (with VFIO there are no hwmon sensors). The driver package installs it; with `insmod`, install it by
hand:

```
sudo ./logger/install.sh                  # --uninstall removes it
sudo systemctl enable --now ami-logger    # it is off by default
```
Set the interval, the storage limits and the directory in `/etc/default/ami-logger`, then run
`sudo systemctl restart ami-logger`. The service runs as the user `ami-logger`; everyone can read the logs.

If the older `v80-logger` runs on the host, first run `sudo systemctl disable --now v80-logger`. Its logs in
`/var/log/v80` are continued.

## Testing

### Scripts
`./tools/test_tools.sh` runs ami-check and ami-report on a fake sysfs.

`./logger/test_ami_logger.sh` runs the logger on a fake sysfs.

### API

The API is tested using *CMocka* using a series of unit tests. Code coverage is provided by *lcov*.

```
cd api/test
mkdir build
cd build
cmake -DCOVERAGE_ENABLE=true -DCMAKE_BUILD_TYPE=Debug ..
make test_coverage
```

Code coverage can be viewed at `build/test_coverage/index.html`.
