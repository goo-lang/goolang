load(":llvm.bzl", "llvm_hermetic_repo", "llvm_host_repo")

def _llvm_ext_impl(_mctx):
    llvm_hermetic_repo(name = "llvm_hermetic")
    llvm_host_repo(name = "llvm_host")

llvm_ext = module_extension(implementation = _llvm_ext_impl)
