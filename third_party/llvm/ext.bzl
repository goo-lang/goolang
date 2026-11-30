load(":llvm.bzl", "llvm_hermetic_repo", "llvm_host_repo")
load(":sysroot.bzl", "ubuntu_noble_sysroot")

def _llvm_ext_impl(_mctx):
    llvm_hermetic_repo(name = "llvm_hermetic")
    llvm_host_repo(name = "llvm_host")
    ubuntu_noble_sysroot(name = "llvm_sysroot")

llvm_ext = module_extension(implementation = _llvm_ext_impl)
