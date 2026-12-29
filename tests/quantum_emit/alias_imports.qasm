OPENQASM 3.0;
include "stdgates.inc";
qubit[1] q;
bit[2] c;

x q[0];
c[0] = measure q[0];
if (c[0] == true) {
  x q[0];
}
c[1] = measure q[0];
reset q[0];
