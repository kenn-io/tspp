// Port of tsc/internal/tsoptions/diagnostics.go (the compiler command line's diagnostics; the build command line
// arrives with --build).

#include "diagnostics/messages.gen.hpp"
#include "tsoptions/tsoptions.hpp"

namespace tspp::tsoptions {

const ParseCommandLineWorkerDiagnostics& compilerOptionsDidYouMeanDiagnostics() {
  static const AlternateModeDiagnostics alternateMode{&diagnostics::Compiler_option_0_may_only_be_used_with_build,
                                                      &buildNameMap()};
  static const ParseCommandLineWorkerDiagnostics result{
      .didYouMean =
          {
              .alternateMode = &alternateMode,
              .optionDeclarations = &optionsDeclarations(),
              .unknownOptionDiagnostic = &diagnostics::Unknown_compiler_option_0,
              .unknownDidYouMeanDiagnostic = &diagnostics::Unknown_compiler_option_0_Did_you_mean_1,
          },
      .optionTypeMismatchDiagnostic = &diagnostics::Compiler_option_0_expects_an_argument,
  };
  return result;
}

}  // namespace tspp::tsoptions
