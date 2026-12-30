# primes, gcd, fibonacci, bubble-ish sort, string reverse
isprime() { local n=$1 i=2; [ $n -lt 2 ] && return 1
  while [ $((i*i)) -le $n ]; do [ $((n%i)) -eq 0 ] && return 1; i=$((i+1)); done; return 0; }
out=; for n in $(seq 1 60); do if isprime $n; then out="$out $n"; fi; done; echo "primes:$out"
gcd() { if [ $2 -eq 0 ]; then echo $1; else gcd $2 $(($1%$2)); fi; }
gcd 1071 462; gcd 17 5
fib() { local a=0 b=1 i; for ((i=0;i<$1;i++)); do echo -n "$a "; local t=$((a+b)); a=$b; b=$t; done; echo; }
fib 15
rev() { local s=$1 r=; while [ -n "$s" ]; do r="${s:0:1}$r"; s=${s:1}; done; echo "$r"; }
rev "hello world"
min=; for x in 5 3 9 1 7; do if [ -z "$min" ] || [ $x -lt $min ]; then min=$x; fi; done; echo $min
hanoi() { [ $1 -eq 0 ] && return; hanoi $(($1-1)) $2 $4 $3; moves=$((moves+1)); hanoi $(($1-1)) $4 $3 $2; }
moves=0; hanoi 6 a b c; echo $moves
s=0; i=0; while ((i < 2000)); do ((s += i * i % 7, i++)); done; echo $s
count=0; for a in {1..20}; do for b in {1..20}; do ((a*a+b*b==25*25)) || ((count++)); done; done; echo $count
