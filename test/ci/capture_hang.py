"""LLDB command: launch the capacity probe asynchronously and capture a hang."""
import os
import time
import struct
import lldb


def capture(debugger, command, result, internal_dict):
    debugger.SetAsync(True)
    target = debugger.GetSelectedTarget()
    process = target.LaunchSimple(None, None, os.getcwd())
    if not process.IsValid():
        result.SetError('Could not launch capacity probe')
        return
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        for stream in (process.GetSTDOUT, process.GetSTDERR):
            output = stream(65536)
            if output:
                print(output, end='', flush=True)
        state = process.GetState()
        if state in (lldb.eStateExited, lldb.eStateCrashed, lldb.eStateStopped):
            break
        time.sleep(0.05)
    if process.GetState() in (lldb.eStateRunning, lldb.eStateStepping):
        print('Capacity probe still running after 8s; stopping for thread snapshot', flush=True)
        print(process.Stop(), flush=True)
    if process.GetState() in (lldb.eStateStopped, lldb.eStateCrashed):
        for thread in process:
            print('THREAD', thread.GetThreadID(), thread.GetStopDescription(256), flush=True)
            for index, frame in enumerate(thread):
                if index >= 32:
                    break
                print(frame, flush=True)
            top = thread.GetFrameAtIndex(0)
            if 'windows' in target.GetTriple() and 'aarch64' in target.GetTriple():
                # Some Windows system frames retain authenticated return-address
                # bits which this LLDB cannot unwind. Keep a bounded raw FP chain
                # alongside the normal unwinder; normalize only code addresses.
                fp = top.FindRegister('fp').GetValueAsUnsigned()
                if not fp:
                    fp = top.FindRegister('x29').GetValueAsUnsigned()
                for _ in range(32):
                    error = lldb.SBError()
                    memory = process.ReadMemory(fp, 16, error)
                    if error.Fail() or len(memory) != 16:
                        break
                    parent, saved_lr = struct.unpack('<QQ', memory)
                    pc = saved_lr & ((1 << 47) - 1)
                    print('RAW-FP', hex(fp), hex(saved_lr), target.ResolveLoadAddress(pc), flush=True)
                    if parent <= fp or parent - fp > 128 * 1024 * 1024:
                        break
                    fp = parent
            registers = top.GetRegisters()
            if registers.GetSize():
                for register in registers.GetValueAtIndex(0):
                    print(register.GetName(), register.GetValue(), flush=True)
            for frame in thread:
                function = frame.GetFunctionName() or ''
                if 'Scheduler::' not in function:
                    continue
                owner = frame.FindVariable('this')
                if owner.IsValid() and owner.GetValueAsUnsigned():
                    scheduler = owner.Dereference()
                    print('Scheduler frame', function, flush=True)
                    for member in ('idlePCount_', 'globalSize_', 'nativeReturnPending_',
                                   'nativeWaiters_', 'timers_', 'stackfulCount_', 'stackfulQueue_'):
                        value = scheduler.GetChildMemberWithName(member)
                        if value.IsValid():
                            summary = value.GetSummary() or value.GetValue()
                            if not summary and value.GetNumChildren():
                                summary = value.GetChildAtIndex(0).GetValue()
                            print(member, summary or value.GetTypeName(), flush=True)
                    break
    print('Final state:', process.GetState(), 'exit:', process.GetExitStatus(), flush=True)
    process.Kill()


def __lldb_init_module(debugger, internal_dict):
    debugger.HandleCommand('command script add -f capture_hang.capture capture-hang')
