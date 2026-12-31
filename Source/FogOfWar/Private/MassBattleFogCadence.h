#pragma once

namespace UE::FogOfWar
{
	// 按逻辑帧号跨过的采样边界刷新。补帧后只提交一次，回退时由调用方重建视野。
	inline bool CrossedSampleBoundary(int32 PreviousTick, int32 Tick, float StepSeconds, float RateHz)
	{
		// 整数帧率先还原分母，避免 1/50 秒的浮点近似把第 50 帧推迟到 51。
		const double Frequency = 1.0 / StepSeconds;
		const int64 WholeHz = static_cast<int64>(Frequency + 0.5);
		const double StepsPerSecond = (WholeHz > 0 && 1.0f / static_cast<float>(WholeHz) == StepSeconds)
			? static_cast<double>(WholeHz) : Frequency;
		const double Rate = RateHz;
		return static_cast<int64>(Tick * Rate / StepsPerSecond)
			!= static_cast<int64>(PreviousTick * Rate / StepsPerSecond);
	}

	inline bool IsSampleFrame(int32 Tick, float StepSeconds, float RateHz)
	{
		return CrossedSampleBoundary(Tick - 1, Tick, StepSeconds, RateHz);
	}
}
