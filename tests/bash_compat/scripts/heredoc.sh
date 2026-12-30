name=World
cat <<EOF
Hello $name $(echo sub) $((2+3)) \$name `echo bt`
  "quotes" 'stay' \\ \n
EOF
cat <<'EOF'
Hello $name $(echo sub)
EOF
cat <<-EOF
	tabs stripped
		twice
	EOF
cat <<A; cat <<B
first
A
second
B
if true; then
cat <<X | tr a-z A-Z
inside if
X
fi
x=$(cat <<E1
in sub $name
E1
)
echo "$x"
cat <<EOF
line one \
joined
EOF
f() { cat <<EOF
arg $1
EOF
}
f a; f b
while read a b; do echo "$b-$a"; done <<EOF
1 one
2 two three
EOF
cat <<EOF
EOF
echo done
