# xfce4-nvidia-graph

Two graphs for the Xfce panel, with a small task manager that slides out when you click them.

- **NVIDIA GPU Graph** shows the GPU load. Hover for the load, VRAM and temperature.
- **CPU Graph with task manager** is the stock Xfce CPU graph. Hover for the load, RAM and temperature.

## The task manager

Left-click either graph to see which apps use the most. The CPU graph opens it sorted by CPU, the GPU graph by GPU.

- CPU, RAM, GPU and VRAM use per app, with all processes of an app added up
- Click a column header to sort by it
- **End task** asks for a second click, then asks the app to quit. If the app is still running after 3 seconds, it offers **Force quit**.
- Only your own processes can be ended, and core desktop processes are protected
- Close it with Esc, by clicking the graph again, or by clicking elsewhere

## Requirements

- The Xfce panel on X11 (tested with 4.20)
- The proprietary or open-kernel-module NVIDIA driver, with its NVML library (`libnvidia-ml.so.1`). Nouveau is not supported.

The plugin asks the driver for everything at run time, so it needs no list of card models and no CUDA. If a card does not report a value, for example the load on some old models, that value is left out. With more than one card, right-click the GPU graph, open **Graphics card** and pick one.

It has been tested on one machine: Debian 13, Xfce 4.20, GeForce GTX 1660 Ti. Reports from other cards are welcome.

## Install

On Debian or Ubuntu:

```bash
sudo apt install build-essential pkg-config libgtk-3-dev libxfce4panel-2.0-dev libxfce4ui-2-dev libxfce4util-dev libxfconf-0-dev
```

If your driver came from Debian packages, also make sure `libnvidia-ml1` is installed.

```bash
git clone https://github.com/Enigmancrack/xfce4-nvidia-graph.git
cd xfce4-nvidia-graph
make
sudo make install
```

Then right-click the panel, choose **Panel > Add New Items** and add the graphs. To remove the plugins, take them off the panel and run `sudo make uninstall`.

## Known limits

- On laptops with switchable graphics, reading the card regularly may keep it from powering down.
- Per-app GPU load depends on the driver. Some cards and drivers only report VRAM.
- The interface is in English. The settings dialog of the CPU graph comes from upstream.

## Credits and license

The CPU graph is a modified copy of [xfce4-cpugraph-plugin](https://gitlab.xfce.org/panel-plugins/xfce4-cpugraph-plugin) 1.2.10. Its authors are listed in [cpugraph/AUTHORS](cpugraph/AUTHORS). This project is not affiliated with Xfce or NVIDIA.

GPL-2.0-or-later, see [LICENSE](LICENSE).
