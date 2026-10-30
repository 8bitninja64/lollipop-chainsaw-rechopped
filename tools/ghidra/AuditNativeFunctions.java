// Export original instructions, references and decompiler output for selected functions.
// @category Lollipop
import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.*;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.*;
import java.io.*;

public class AuditNativeFunctions extends GhidraScript {
    public void run() throws Exception {
        String[] args = getScriptArgs();
        if (args.length < 2) throw new IllegalArgumentException("output-file function-address [...]");
        DecompInterface decompiler = new DecompInterface();
        decompiler.openProgram(currentProgram);
        try (PrintWriter out = new PrintWriter(new FileWriter(args[0]))) {
            out.println("Program: " + currentProgram.getName());
            out.println("Language: " + currentProgram.getLanguageID());
            out.println("Image base: " + currentProgram.getImageBase());
            for (int i = 1; i < args.length; ++i) {
                Address address = toAddr(Long.parseUnsignedLong(args[i].replace("0x", ""), 16));
                disassemble(address);
                Function function = getFunctionAt(address);
                if (function == null) function = createFunction(address, "audit_" + address);
                if (function == null) throw new IOException("Cannot define function at " + address);
                out.println("\nFUNCTION " + function.getName() + " " + address);
                InstructionIterator instructions = currentProgram.getListing().getInstructions(function.getBody(), true);
                while (instructions.hasNext()) {
                    Instruction ins = instructions.next();
                    out.println(ins.getAddress() + " " + ins);
                }
                for (var reference : getReferencesTo(address)) out.println("XREF " + reference);
                DecompileResults result = decompiler.decompileFunction(function, 60, monitor);
                if (result.decompileCompleted()) out.println(result.getDecompiledFunction().getC());
                else out.println("DECOMPILATION FAILED: " + result.getErrorMessage());
            }
        } finally { decompiler.dispose(); }
        println("Wrote binary analysis to " + args[0]);
    }
}
