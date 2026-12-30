# hotplug
This project originally started as a bash wrapper for running parallel, independent nwipe instances across multiple drives with live SIGUSR1 progress tracking, automatic udev hot-plug drive wiping, OS/ShredOS boot disk protection, and kernel nwipe_options support. However it then morphed into a C program using ncurses to provide it with the same style as nwipe.


### Video showing the ShredOS Nwipe Manager being armed for immediate wiping.
Video shows no drives initially being selected, system armed with shift S, a drive being plugged into a hotplug bay, and after a minute or so the same drive being removed after the wipe started but before it has finished. This generates retries and then an error, where upon the drive drops into the 'Ready for Removal' box.

[Screencast_20261212_000419.webm](https://github.com/user-attachments/assets/9dfdc552-1cd5-4ac0-b751-a4d3578133d9)

<img width="737" height="379" alt="Screenshot_20261210_221129" src="https://github.com/user-attachments/assets/b6d61968-5e7c-43bf-a995-f6cb47499d9b" />

### Build (Recommended)
```
cmake -B build
cmake --build build
```
The compiled binary will be at build/hotplug. To install it (for example, into /usr/bin during a ShredOS buildroot/image build):

```
cmake --install build --prefix /usr
```

and run with sudo ./hotplug

### Advanced Users - embedded HTTP/JSON server

[HTTP API & PDF Share Reference](HTTP_API_REFERENCE.md)

### Status
Beta release for testing - Use with Caution. It is designed to autonuke inserted drives. Backup any data you don't want to lose.
