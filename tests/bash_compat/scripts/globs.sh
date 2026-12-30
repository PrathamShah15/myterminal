mkdir -p src/lib test; touch src/a.c src/b.c src/a.h src/lib/x.c test/t.c .hidden 'we ird.c' 'st*r.c'
echo */*.c; echo src/*; echo */; echo .*; echo *.c; for f in *.c; do echo "[$f]"; done
echo src/[ab].? src/[!a].*; echo s*/l*/*; ls -d */ | wc -l; echo "src/"*.h; d=src; echo $d/*.h "$d"/*.h "$d/*.h"
echo no/such/*; echo 'st*r'*; echo st\*r*; case src/a.c in *.c) echo cfile;; esac; case src/a.c in src/*) echo in-src;; esac
echo {src,test}/*.c; echo src/{a,b}.c src/{a,zz}.*
