# Linux setup and hardware verification

## Install the Advantech SDK

Run `./install-ubuntu-deps.sh` from the project root for the Ubuntu C++ dependencies and vendor-driver build prerequisites. Download the 64-bit Linux SDK and driver separately. Check the release notes bundled with the download for the tested kernels. The Edge PC used `DAQ_Linux_20261016_64bit.run` on Ubuntu 26.04.1 with kernel `7.0.0-44-generic`. [Advantech Linux SDK and driver](https://www.advantech.com/en-eu/support/details/driver?id=1-LXHFQJ)

Run the vendor installer from the download location. Silent mode works over SSH.

```sh
chmod +x DAQ_Linux_20261016_64bit.run
sudo ./DAQ_Linux_20261016_64bit.run silent install usbidaq edgeclient \
  2>&1 | tee ~/daqnavi-install.log
```

Check the installation log for build errors. `usbidaq` installs the iDAQ driver components and `edgeclient` installs the Ethernet client. On a host with Secure Boot, `Key was rejected by service` can indicate an unsigned module or a signature the kernel does not trust.

When signing is required, use an existing Ubuntu Machine Owner Key (MOK), or run `sudo update-secureboot-policy --new-key` if no key exists. Sign the modules for the running kernel:

```sh
for module in biokernbase bioidaq; do
  sudo "/lib/modules/$(uname -r)/build/scripts/sign-file" sha256 \
    /var/lib/shim-signed/mok/MOK.priv \
    /var/lib/shim-signed/mok/MOK.der \
    "$(modinfo -n "$module")" || break
done
modinfo -F signer biokernbase
modinfo -F signer bioidaq
```

If `sudo mokutil --test-key /var/lib/shim-signed/mok/MOK.der` reports that the certificate needs enrollment, queue it with `sudo mokutil --import /var/lib/shim-signed/mok/MOK.der`. Confirm the request with `sudo mokutil --list-new`. At the next reboot use a monitor and keyboard or a remote boot console to select **Enroll MOK** and enter the one-time password. Recheck signatures after a driver rebuild or kernel update. [Ubuntu Secure Boot and MOK enrollment](https://documentation.ubuntu.com/security/security-features/platform-protections/secure-boot/)

Once installed and trusted, verify module and service state:

```sh
sudo modprobe biokernbase &&
  sudo modprobe bioidaq &&
  sudo systemctl restart daqnavi_kingservice
lsmod | grep -E '^(biokernbase|bioidaq) '
systemctl is-active daqnavi_daemon daqnavi_kingservice
```

Both module names should appear and both services should report `active`. Verify chassis reachability and use the chassis and module names shown by Navigator when configuring a caller.

## Verify Ethernet capture and SSD output

1. Build the Debug target and run the loopback test as described in the [project README](../README.md).
2. Start `VI_AutoAcq --software`. Choose a fresh file on the test SSD and capture about 10 seconds.
3. Stop and save the CLI counts. At default settings expect roughly 100,000 scans and 6.4 MB, depending on the actual duration. The exact size must equal the reported scan count times 64 bytes. Require zero overruns and cache overflows and validate with the [strict parser check](RECORDING_FORMAT.md#verify-or-export-a-recording).

## Check the PFP0 gate

Use the configured PFP0 input voltage levels and compatible wiring. Run the standalone recorder with no arguments, with PFP0 low. Wait for `ARMED`, apply a stable high interval from a known source, then return it low. Check that the file finalizes after the falling edge and that the scan count is consistent with the high interval and measured trigger timing. Repeat across a re-arm to verify that each cycle produces a separate file.

## Check PFP1 clock output

Run `VI_AutoAcq --software --pfp1-clock` with a scope or logic analyzer on the applicable timing interface. At the requested 10 kHz expect a 100 µs period. Measure idle, startup, and shutdown behavior, then count rising edges against the final complete scan count. If using a camera divider, also verify the first expected trigger edge and phase reset over repeated runs. A nominal frame interval or total frame count alone leaves edge-to-scan alignment unverified.

## Existing commissioning evidence

Case 2 software capture and paired C350 recording were exercised through the PLC HMI. The accepted runs and known surplus trailing-frame behavior are recorded in the controller project. The exact PFP1 edge-to-scan relationship and the standalone Case 1 PFP0 gate remain open. [Case 2 commissioning record](../../AcquisitionController/docs/CASE2_COMMISSIONING.md)
