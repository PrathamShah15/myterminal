echo "one
two" three \
four
echo "Files in $(basename $(pwd) | wc -l): $(ls | \
wc -l)"
echo 'single
quoted $x'
x=$(
  # a comment
  echo a
  echo b
)
echo "$x"
true &&
echo and-newline
false ||
  echo or-newline
echo a |
  tr a b
for i in 1 \
  2
do
  echo $i
done
case x
in
  x) echo c ;;
esac
foo() 
{
  echo body
}
foo
echo `echo multi
echo line`
