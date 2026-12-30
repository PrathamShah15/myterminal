#!/bin/bash
# the example script of the project specification
cat > check.sh <<'EOF'
#!/bin/bash
if [ -f "$1" ]; then
echo "File exists, compiling..."
gcc "$1" -o myprog
else
echo "Source file missing!"
fi
EOF
chmod +x check.sh
echo 'int main(void){return 7;}' > myprog.c
./check.sh myprog.c
./myprog; echo $?
bash check.sh nothere.c
source check.sh nothere.c
echo 'if true; then echo x' > broken.sh
bash broken.sh 2>/dev/null; echo $?
