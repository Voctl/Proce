proclens - tiny process viewer
=============================

proclens is a minimal process viewer for linux. it reads /proc directly and
shows what is running, live. no daemon, no config, no dependencies beyond
ncurses.

build
-----

make

usage
-----

./proclens [-d sec] [-s rss|pid|name|cpu] [-f str] [-v]

keys
----

j / ↓      down        ↑        up
pgup/pgdn  page         g/home   top
g/end      end          s        cycle sort
/          filter       esc      clear filter
+ / -      interval     ?        help
k          kill (y)     q        quit

license
-------

gplv3. see license.
