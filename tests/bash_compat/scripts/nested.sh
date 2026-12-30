grade() {
    if [ $1 -ge 90 ]; then echo A
    elif [ $1 -ge 80 ]; then
        if [ $1 -ge 85 ]; then echo B+; else echo B; fi
    elif [ $1 -ge 70 ]
    then echo C
    else echo F; fi
}
for m in 95 87 81 75 12; do echo "$m $(grade $m)"; done
