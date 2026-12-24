proclens - tiny process viewer
=============================

proclens is a minimal process viewer for Linux. It reads /proc directly and
shows what is running, live. No daemon, no config, no dependencies beyond
ncurses.

Build
-----

make

Usage
-----

./proclens [-d sec] [-s rss|pid|name|cpu] [-f str] [-v]

Keys
----

j / ↓      down        ↑        up
PgUp/PgDn  page         g/Home   top
G/End      end          s        cycle sort
/          filter       Esc      clear filter
+ / -      interval     ?        help
k          kill (y)     q        quit

License
-------

GPLv3. See LICENSE.
