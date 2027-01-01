# This file is a part of Julia. License is MIT: https://julialang.org/license

using Test

# interpreted but inferred/optimized top-level expressions with vars
let code = """
           while true
               try
                   this_is_undefined_29213
                   ed = 0
                   break
               finally
                   break
               end
           end
           print(42)
           """
    @test read(`$(Base.julia_cmd()) --startup-file=no --compile=min -e $code`, String) == "42"
end

let code = "Threads.atomic_add!(Threads.Atomic{Int}(40), 2)"
    @test read(`$(Base.julia_cmd()) --startup-file=no --compile=min -E $code`, String) == "40\n"
end

let p = Pipe(),
    c = pipeline(`$(Base.julia_cmd()) --startup-file=no --compile=min -E 'error()'`, stderr=p)
    proc = run(c, wait=false)
    readline(p)
    @test readline(p) == "Stacktrace:"
    wait(proc)
    close(p)
end

# Test generated function behavior in interpreter
@test success(pipeline(`$(Base.julia_cmd()) --compile=min -E 'include("staged.jl")'`; stderr))

# Test contextual execution mechanism in interpreter (#54360)
let compiler_contextual_test = escape_string(joinpath(@__DIR__,"../Compiler/test/contextual.jl"))
    @test success(pipeline(`$(Base.julia_cmd()) --compile=min -E "include(\"$compiler_contextual_test\")"`; stderr))
end

# Interpreted calls to builtins and intrinsics, which skip dispatch, return and throw as dispatched ones do
let code = """
           callit(f, x...) = f(x...)
           g(x) = (getfield((a = x,), :a), Core.Intrinsics.add_int(x, 1), tuple(x...), callit(isa, x, Int))
           print(g(1))
           for f in (() -> getfield(1, :x), () -> callit(getfield), () -> Core.Intrinsics.add_int(1))
               try
                   f()
               catch e
                   print(" ", typeof(e))
               end
           end
           """
    @test read(`$(Base.julia_cmd()) --startup-file=no --compile=min -e $code`, String) ==
        "(1, 2, (1,), true) FieldError ArgumentError ArgumentError"
end

# An interpreted frame lets go of a value once nothing after reads it, as compiled code
# does (#52533, #54275), and keeps what GC.@preserve names until its region ends
let code = """
           mutable struct Obj end
           function made(freed)
               x = Obj()
               finalizer(_ -> (freed[] = true), x)
               return x
           end
           function after_try(freed, throws)
               b = nothing
               try
                   b = made(freed)
                   throws && error()
                   Base.inferencebarrier(identity)(nothing)
               catch
                   Base.donotdelete(b)
               end
               b = nothing
               GC.gc(true); GC.gc(true)
               return freed[]
           end
           function unused_result(freed)
               made(freed)
               GC.gc(true); GC.gc(true)
               return freed[]
           end
           function preserved(freed)
               x = made(freed)
               r = GC.@preserve x begin
                   GC.gc(true); GC.gc(true)
                   freed[]
               end
               return r
           end
           print((after_try(Ref(false), false), after_try(Ref(false), true),
                  unused_result(Ref(false)), preserved(Ref(false))))
           """
    @test read(`$(Base.julia_cmd()) --startup-file=no --compile=min -e $code`, String) ==
        "(true, true, true, false)"
end
