# VideoPlayer

Video Player for FreeBSD-X.

Opens what you pick, drop on it or open from Files. Choose the folder your videos are in
and it lists them, finds the subtitles beside each (SRT, WebVTT, ASS, SMI) and goes on to
the next. It may read that folder and change nothing in it; take it back in Settings >
System > Folders Apps May Read.

| Key | |
|---|---|
| Space, P | play, pause |
| Left, Right | ten seconds back, on (Shift: a minute) |
| Up, Down, M | volume, sound off |
| F, Esc | full screen, leave it |
| N, B | next video, the one before |
| S | subtitles on, off |
| 0 | from the beginning |

Part of **FreeBSD-X**, a GUI platform for FreeBSD. The full workspace is a
multi-repo project assembled with the [`repo`](https://gerrit.googlesource.com/git-repo)
tool:

```sh
repo init -u https://github.com/freebsd-x/manifest.git
repo sync
```

## License

Released under the MIT License — see [LICENSE](LICENSE).
