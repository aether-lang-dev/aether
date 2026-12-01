- **A package library's unused constant gets no static when the entry has
  a constant of the same name.** The sweep named an imported constant by
  the bare name its module wrote as well as its merged one, so an entry
  file's own `const BASE` kept every package module's `BASE`, each a static
  nothing referenced, and `gcc -Wall -Werror` failed. A constant is now
  named only by its merged name, which every use of it carries (#3892).
