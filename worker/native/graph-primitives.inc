double GraphPercent(const double value)
{
    return GraphKnown(value) ? 100*value : EMPTY_VALUE;
}

double GraphRange(const int lag)
{
    double high = GraphPrice(PRICE_HIGH, lag+1);
    double low = GraphPrice(PRICE_LOW, lag+1);
    double prev = GraphPrice(PRICE_CLOSE, lag+2);
    if(!GraphKnown(high) || !GraphKnown(low) || !GraphKnown(prev)) return EMPTY_VALUE;
    return MathMax(high-low, MathMax(MathAbs(high-prev), MathAbs(low-prev)));
}

double GraphDelta(const double current, const double previous, const bool relative)
{
    if(!GraphKnown(current) || !GraphKnown(previous) || (relative && previous == 0)) return EMPTY_VALUE;
    return relative ? (current-previous)/previous : current-previous;
}

double GraphMath(const double a, const double b, const int op)
{
    if(!GraphKnown(a) || !GraphKnown(b)) return EMPTY_VALUE;
    switch(op)
    {
        case 0: return a+b;
        case 1: return a-b;
        case 2: return a*b;
        case 3: return b == 0 ? EMPTY_VALUE : a/b;
        case 4: return MathMin(a,b);
        case 5: return MathMax(a,b);
    }
    return EMPTY_VALUE;
}

double GraphCompare(const double a, const double b, const int op)
{
    if(!GraphKnown(a) || !GraphKnown(b)) return EMPTY_VALUE;
    switch(op)
    {
        case 0: return a > b;
        case 1: return a >= b;
        case 2: return a < b;
        case 3: return a <= b;
        case 4: return a == b;
        case 5: return a != b;
    }
    return EMPTY_VALUE;
}

double GraphCross(const int left, const int right, const bool above)
{
    double a = GraphValue(left, 0), b = GraphValue(right, 0);
    double p = GraphValue(left, 1), q = GraphValue(right, 1);
    if(!GraphKnown(a) || !GraphKnown(b) || !GraphKnown(p) || !GraphKnown(q)) return EMPTY_VALUE;
    return above ? a > b && p <= q : a < b && p >= q;
}

double GraphBounds(const double value, const double lower, const double upper, const bool clamp)
{
    if(!GraphKnown(value) || !GraphKnown(lower) || !GraphKnown(upper) || lower > upper) return EMPTY_VALUE;
    return clamp ? MathMax(lower, MathMin(value, upper)) : (double)(value >= lower && value <= upper);
}

double GraphLogic(const int positives, const int missing, const int count, const bool exclusive)
{
    if(exclusive) return missing > 0 ? EMPTY_VALUE : (double)(positives % 2);
    if(positives >= count) return 1;
    if(positives + missing < count) return 0;
    return EMPTY_VALUE;
}

double GraphCount(const int source, const int period, const bool consecutive)
{
    int positive = 0, unknown = 0;
    for(int i = 0; i < period; i++)
    {
        double value = GraphValue(source, i);
        if(consecutive && value == 0) return 0;
        if(!GraphKnown(value)) unknown++;
        else if(value == 1) positive++;
    }
    if(unknown != 0) return EMPTY_VALUE;
    return consecutive ? (double)(positive == period) : (double)positive;
}

double GraphWindow(const int source, const int period, const int mode)
{
    double mean = 0, m2 = 0, extreme = EMPTY_VALUE;
    for(int i = period-1; i >= 0; i--)
    {
        double value = GraphValue(source, i);
        if(mode == 4) value = GraphDelta(value, GraphValue(source, i+1), true);
        if(!GraphKnown(value)) return EMPTY_VALUE;
        if(i == period-1) extreme = value;
        else if(mode == 1) extreme = MathMax(extreme, value);
        else if(mode == 2) extreme = MathMin(extreme, value);
        double delta = value-mean;
        mean += delta/(period-i);
        m2 += delta*(value-mean);
    }
    if(mode == 1 || mode == 2) return extreme;
    if(mode == 3 || mode == 4) return MathSqrt(MathMax(0, m2/period));
    return mean;
}

double GraphAtrSma(const int period)
{
    double sum = 0;
    for(int i = 0; i < period; i++)
    {
        double range = GraphRange(i);
        if(!GraphKnown(range)) return EMPTY_VALUE;
        sum += range;
    }
    return sum/period;
}

double GraphAverage(const int state, const int source, const int period, const bool atr)
{
    double value = atr ? GraphRange(0) : GraphValue(source, 0);
    if(!GraphKnown(value)) { graph_ready[state] = false; return EMPTY_VALUE; }
    if(!graph_ready[state])
    {
        graph_state_a[state] = atr ? GraphAtrSma(period) : GraphWindow(source, period, 0);
        graph_ready[state] = GraphKnown(graph_state_a[state]);
        return graph_state_a[state];
    }
    double weight = atr ? 1.0/period : 2.0/(period+1);
    graph_state_a[state] += (value-graph_state_a[state])*weight;
    return graph_state_a[state];
}

double GraphRsi(const int state, const int source, const int period)
{
    double change = GraphDelta(GraphValue(source, 0), GraphValue(source, 1), false);
    if(!GraphKnown(change)) { graph_ready[state] = false; return EMPTY_VALUE; }
    if(!graph_ready[state])
    {
        double up = 0, down = 0;
        for(int i = 0; i < period; i++)
        {
            double delta = GraphDelta(GraphValue(source, i), GraphValue(source, i+1), false);
            if(!GraphKnown(delta)) return EMPTY_VALUE;
            up += MathMax(0, delta);
            down += MathMax(0, -delta);
        }
        graph_state_a[state] = up/period;
        graph_state_b[state] = down/period;
        graph_ready[state] = true;
    }
    else
    {
        graph_state_a[state] += (MathMax(0, change)-graph_state_a[state])/period;
        graph_state_b[state] += (MathMax(0, -change)-graph_state_b[state])/period;
    }
    double sum = graph_state_a[state]+graph_state_b[state];
    return sum == 0 ? 50 : 100*graph_state_a[state]/sum;
}

double GraphSequence(const int state, const double arm, const double confirm, const double invalidate,
                     const int bars, const bool same_bar, const bool rearm)
{
    int age = graph_age[state];
    if(invalidate == 1)
    {
        graph_ready[state] = false;
        return 0;
    }
    bool armed = graph_ready[state] && graph_step-age <= bars;
    if(invalidate == 0 && confirm == 1 && (armed || (same_bar && arm == 1)))
    {
        graph_ready[state] = false;
        return 1;
    }
    if(arm == 1 && invalidate == 0 && (!armed || rearm))
    {
        graph_age[state] = graph_step;
        armed = true;
    }
    graph_ready[state] = armed;
    if(!GraphKnown(invalidate) || (armed && !GraphKnown(confirm))) return EMPTY_VALUE;
    return 0;
}

double GraphLatch(const int state, const double arm, const double reset, const bool arm_first)
{
    if(!GraphKnown(arm) || !GraphKnown(reset)) return EMPTY_VALUE;
    if(reset == 1 || arm == 1) graph_ready[state] = arm == 1 && (reset != 1 || arm_first);
    return graph_ready[state];
}

double GraphAge(const int state, const double trigger, const int bars, const int mode)
{
    if(!GraphKnown(trigger)) return EMPTY_VALUE;
    if(trigger == 1)
    {
        graph_ready[state] = true;
        graph_age[state] = graph_step;
    }
    if(!graph_ready[state]) return mode == 0 ? EMPTY_VALUE : (double)(mode == 2);
    int age = graph_step-graph_age[state];
    if(mode == 1) return age >= bars;
    if(mode == 2) return age > bars;
    return age;
}

double GraphCapture(const int state, const double value, const double trigger, const double reset)
{
    if(!GraphKnown(reset) || !GraphKnown(trigger)) return EMPTY_VALUE;
    if(reset == 1) graph_ready[state] = false;
    else if(trigger == 1)
    {
        graph_ready[state] = GraphKnown(value);
        graph_state_a[state] = value;
    }
    return graph_ready[state] ? graph_state_a[state] : EMPTY_VALUE;
}

double GraphHysteresis(const int state, const double value, const double high, const double low)
{
    if(!GraphKnown(value) || !GraphKnown(high) || !GraphKnown(low) || low >= high) return EMPTY_VALUE;
    if(value >= high) graph_ready[state] = true;
    else if(value <= low) graph_ready[state] = false;
    return graph_ready[state];
}
