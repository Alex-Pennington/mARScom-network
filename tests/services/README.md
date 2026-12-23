Service tables for the core's tests, in the format of greybeard-ale
`docs/services.md`. `amateur.json` is an exact copy of greybeard-ale's public
`plans/services/amateur.json`, checked by greybeard-ale's offline gate and
here by the `amateur_table` test against the SHA-256 pinned in
`tests/check_amateur_table.cmake`. Update the copy and the pin together.
`mars.json` has the MARS table's structure with made-up values only:
the real MARS values are restricted and never enter a repo. Tests copy these
files into a temporary directory and pass it as `--services-dir`.

`mars.json` carries the two optional identity columns, `messages.originator_prefix`
("MARS STATION") and `messages.channel_designator` ("MMM"), the words of the public
traffic samples. `amateur.json` carries neither, so it is the table that loads
without them (docs/api.md, compose_form, "Where the identity defaults come from").
