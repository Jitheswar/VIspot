// Ghidra pre-script: disable analyzers that are expensive on a ~115 MB exe and not
// needed for targeted decompilation (REA decompiles functions on demand).
import ghidra.app.script.GhidraScript;
import java.util.Map;

public class VispotLeanAnalysis extends GhidraScript {
    private static final String[] OFF = {
        "Embedded Media", "Function ID", "Library Identification",
        "Decompiler Parameter ID", "Decompiler Switch Analysis", "Stack",
        "Aggressive Instruction Finder", "Non-Returning Functions - Discovered",
        "Create Address Tables", "Scalar Operand References", "Condense Filler Bytes",
        "Demangler Microsoft", "Variadic Function Signature Override",
        "Function Start Search", "Function Start Search After Code", "Function Start Search After Data",
        "Apply Data Archives", "DWARF", "PDB Universal", "PDB MSDIA",
    };
    @Override
    public void run() throws Exception {
        Map<String, String> opts = getCurrentAnalysisOptionsAndValues(currentProgram);
        for (String name : OFF) {
            if (opts.containsKey(name)) {
                setAnalysisOption(currentProgram, name, "false");
                println("vispot: analyzer off: " + name);
            }
        }
    }
}
