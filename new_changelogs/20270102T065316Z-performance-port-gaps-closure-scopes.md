- **Code generation no longer walks the whole program for each closure's
  captures.** Which closure a scope is, and which scope a closure sits in, come
  from one walk. An application with some hundreds of closures generates its C
  in 2.1 s, from 11.3 s.
