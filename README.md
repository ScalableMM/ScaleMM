# ScaleMM

This repository contains the ScaleMM implementation, including a modified Linux 6.6.8 kernel, the `module_buddy` kernel module, and experimental scripts for performance evaluation.

## Repository Structure

```text
ScaleMM/
├── linux-6.6.8/       # Linux 6.6.8 kernel source
├── module_buddy/      # ScaleMM kernel module
├── scripts/           # Experimental and benchmarking scripts
├── insert_module.sh   # Load the module
└── end_module.sh      # Unload the module
```

## 1. Kernel Compilation and Installation

First, compile and install the Linux kernel provided in this repository.

```bash
cd linux-6.6.8

# Compile the kernel
make -j$(nproc)

# Install kernel modules
sudo make -j$(nproc) INSTALL_MOD_STRIP=1 modules_install

# Install the kernel
sudo make -j$(nproc) install
```

After installation, configure GRUB to boot the newly installed kernel.

For Ubuntu/Debian systems, update the GRUB configuration:

```bash
sudo update-grub
```

Reboot the system and boot into the newly installed kernel.

```bash
sudo reboot
```

After rebooting, verify that the new kernel is running:

```bash
uname -r
```

## 2. Kernel Module Compilation

After booting into the newly installed kernel, compile the `module_buddy` module.

From the repository root:

```bash
cd module_buddy
make
```

This generates the `module_buddy.ko` kernel module.

Once compilation is complete, return to the repository root:

```bash
cd ..
```

## 3. Loading and Unloading the Module

### Load the module

Run the following script from the repository root:

```bash
sudo bash ./insert_module.sh
```

The script performs the following operations:

1. Disables swap.
2. Loads the `lz4_compress` dependency.
3. Inserts the `module_buddy.ko` kernel module using `insmod`.

### Unload the module

To remove the module from the running kernel:

```bash
sudo bash ./end_module.sh
```

This script unloads `module_buddy` using `rmmod`.

## 4. Experiments and Evaluation

All experiment-related scripts and benchmarking workloads are located in the `scripts/` directory.

The directory contains scripts for running workloads, measuring performance, and evaluating memory-related behavior.

In particular:

- `measure.py`: Measures ScaleMM pool utilization and compression statistics during workload execution.
- `measure_stress.py`: Measures system resource usage, including CPU utilization, memory usage, and page allocation.
- Other directories and scripts contain experimental workloads and benchmark configurations.

Please refer to the `scripts/` directory for the corresponding experiment scripts and execution details.

## Notes

- Make sure the system is booted into the newly installed Linux kernel before compiling the kernel module.
- The module must be compiled against the currently running kernel.
- The `insert_module.sh` script disables swap before loading the module. Ensure sufficient available memory before running it.
- Root privileges are required for kernel installation and module insertion/removal.
