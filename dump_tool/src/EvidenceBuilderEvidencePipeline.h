#pragma once

#include "EvidenceBuilderPrivate.h"

namespace skydiag::dump_tool::internal {

std::wstring DescribeCaptureProfileEvidence(const AnalysisResult& r, bool en);
std::wstring DescribeRecaptureEvaluationEvidence(const AnalysisResult& r, bool en);
std::wstring DescribeSymbolRuntimeEvidence(const AnalysisResult& r, bool en);
std::wstring DescribeFreezeSupportQuality(std::string_view supportQuality, bool en);
bool HasDenseFirstChanceLoadingWindow(const FirstChanceSummary& summary);
bool CandidateHasScorableFirstChanceSupport(const AnalysisResult& r, const ActionableCandidate& candidate);
bool CandidateHasScorableHistorySupport(const AnalysisResult& r, const ActionableCandidate& candidate);
std::wstring DescribeRecaptureReason(std::string_view reasonId, bool en);

bool HasScorableFirstChanceContext(const FirstChanceSummary& summary);
std::wstring DescribeFirstChanceSupport(const FirstChanceSummary& summary, bool en);

void BuildCrashLoggerEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx);
void BuildSuspectEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx);
void BuildResourceEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx);
void BuildProblematicModuleEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx);
void BuildMemoryEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx);
void BuildGpuDriverEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx);
void BuildDisplayChangeEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx);
void BuildHitchAndFreezeEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx);
void BuildModuleClassificationEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx);
void BuildWctEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx);
void BuildHistoryEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx);

}  // namespace skydiag::dump_tool::internal
