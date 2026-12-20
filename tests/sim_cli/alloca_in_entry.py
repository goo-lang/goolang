# Fails (exit 1) when any function has an alloca outside its entry block.
# An alloca in a loop body takes new stack on every iteration.
import re,sys
ir=open(sys.argv[1]).read()
bad=0
for fn in re.finditer(r'^define [^\n]*@(\S+?)\(.*?\n}\n',ir,re.S|re.M):
    lines=fn.group(0).splitlines()
    seen_label=0
    for l in lines[1:]:
        if re.match(r'^[\w.$-]+:',l):
            seen_label+=1
        elif ' alloca ' in l and seen_label>1:
            print(fn.group(1),l.strip()); bad+=1
sys.exit(1 if bad else 0)
