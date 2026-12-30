seq 1 200000 | sort -rn | head -3
cat /etc/passwd | cut -d: -f1 | sort | uniq | wc -l > n; [ $(cat n) -gt 1 ] && echo many
echo a | cat | cat | cat | cat | cat | cat | cat | cat | cat | cat | cat | cat | cat | cat
yes | head -5 | wc -l
for i in 3 1 2; do echo $i; done | sort | while read x; do echo "got $x"; done
{ echo a; echo b; } | (cat; echo c) | grep -v b
if echo match | grep -q match; then echo found; fi
printf 'b\na\n' > in.txt; sort < in.txt > out.txt; cat out.txt
touch t1.txt t2.txt; ls t*.txt | xargs rm; ls t*.txt 2>/dev/null | wc -l
echo "$(seq 5 | tac | tr '\n' ' ')"
dd if=/dev/zero bs=1000 count=300 2>/dev/null | wc -c
sort < in.txt & sort < in.txt & wait; echo both
f() { while read l; do echo "<$l>"; done; }; seq 3 | f | tail -1
ls /nonexistent 2>&1 | wc -l
echo keep > k; cat k | cat > k2; cat k2
seq 1000 | { head -1; } ; echo "${?}"
