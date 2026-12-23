# tests/services/amateur.json is an exact copy of the shipped table:
#   repo    https://github.com/Alex-Pennington/greybeard-ale-public
#   path    plans/services/amateur.json
#   commit  76d5c2b940365713f88582571730d332f2f2e8e6
# To update it, copy the file from the new commit and change the commit above
# and the digest below together. The check is offline.
set(shipped d87086ea05538a967c0593c9e0273401db6ebf348d278bf36be2ef433e32ca6f)

file(SHA256 "${TABLE}" actual)
if(NOT actual STREQUAL shipped)
  message(FATAL_ERROR "${TABLE} differs from the shipped amateur table\n"
                      "expected ${shipped}\nactual   ${actual}")
endif()
