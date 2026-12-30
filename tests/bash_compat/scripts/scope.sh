a=1
( a=2; b=3; echo $a $b ); echo "$a [$b]"
echo x | { read v; echo $v; }; echo "[$v]"
f() { a=5; local c=6; g; }; g() { echo "g sees $c"; c=7; }; f; echo "$a [$c]"
export E1=one; bash -c 'echo $E1 $0 $1' zero uno
cat > s.sh <<'EOF'
echo "args $# $1 [$a] [$E1]"
E1=changed; exit 9
EOF
chmod +x s.sh; ./s.sh p q; echo $? $E1; bash s.sh; echo $?; bash -e s.sh z; echo $?
echo 'echo no shebang $1' > ns; chmod +x ns; ./ns ok
printf '#!/usr/bin/env python3\nprint("py")\n' > p.py; chmod +x p.py; ./p.py
printf '#!/bin/sh\necho "sh $0"\n' > sh1; chmod +x sh1; ./sh1
. ./s.sh dot; echo unreachable
