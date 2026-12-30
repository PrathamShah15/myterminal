d() { if [ $1 -gt 0 ]; then d $(($1-1)); else echo bottom; fi; }
d 200
echo $(echo $(echo $(echo $(echo $(echo six)))))
x=1; x=$((x+$(echo $((x+1))))); echo $x
eval "eval \"eval 'echo triple'\""
cat > r.sh <<'EOF'
n=$1; if [ $n -gt 0 ]; then echo $n; ./r.sh $((n-1)); fi
EOF
chmod +x r.sh; ./r.sh 4
