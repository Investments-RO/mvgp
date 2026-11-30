#property strict
#property script_show_inputs

input string HistorySymbol = "";
input datetime FromUtc = 0;
input datetime UntilUtc = 0;
input int BrokerUtcOffsetMinutes = 0;
input string OutputPrefix = "mvgp-history";

bool ValidPrefix(const string prefix)
{
    const int length = StringLen(prefix);
    if(length == 0 || length > 64)
        return false;
    for(int i = 0; i < length; ++i)
    {
        const ushort c = StringGetCharacter(prefix, i);
        if(!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
             (c >= '0' && c <= '9') || c == '-' || c == '_'))
            return false;
    }
    return true;
}

string UtcTimestamp(const datetime timestamp)
{
    MqlDateTime parts;
    if(!TimeToStruct(timestamp, parts))
        return "";
    return StringFormat("%04d-%02d-%02dT%02d:%02d:%02dZ", parts.year, parts.mon, parts.day,
                        parts.hour, parts.min, parts.sec);
}

int DownloadRates(const string symbol, const ENUM_TIMEFRAMES period, const datetime start,
                  const datetime stop, MqlRates &rates[])
{
    int error = 0;
    long first = 0;
    for(int attempt = 0; attempt < 8 && !IsStopped(); ++attempt)
    {
        ResetLastError();
        const int copied = CopyRates(symbol, period, start, stop, rates);
        error = GetLastError();
        first = SeriesInfoInteger(symbol, period, SERIES_FIRSTDATE);
        if(copied > 0 && first > 0 && first <= (long)start &&
           SeriesInfoInteger(symbol, period, SERIES_SYNCHRONIZED) &&
           copied == Bars(symbol, period, start, stop))
            return copied;
        if(attempt < 7)
            Sleep(1000);
    }
    PrintFormat("%s history unavailable or incomplete for %s (terminal error %d, first available %s). "
                "Check the broker coverage and terminal Max bars in chart.",
                EnumToString(period), symbol, error, TimeToString((datetime)first, TIME_DATE | TIME_MINUTES));
    return -1;
}

bool ExportRates(const string symbol, const ENUM_TIMEFRAMES period, const datetime from_utc,
                 const datetime until_utc, const long offset, const int digits, const string path)
{
    MqlRates rates[];
    const datetime start = (datetime)((long)from_utc + offset);
    const datetime stop = (datetime)((long)until_utc + offset - 1);
    const int count = DownloadRates(symbol, period, start, stop, rates);
    if(count < 3)
    {
        if(count >= 0)
            PrintFormat("At least three bars of %s are required.", EnumToString(period));
        return false;
    }
    const int output = FileOpen(path, FILE_WRITE | FILE_CSV | FILE_ANSI, ',', CP_UTF8);
    if(output == INVALID_HANDLE)
    {
        PrintFormat("Cannot open %s (terminal error %d).", path, GetLastError());
        return false;
    }
    const int seconds = PeriodSeconds(period);
    bool success = FileWrite(output, "timestamp", "open", "high", "low", "close", "tick_volume") > 0;
    datetime previous = 0;
    for(int i = 0; i < count && success && !IsStopped(); ++i)
    {
        const datetime utc = (datetime)((long)rates[i].time - offset);
        const string stamp = UtcTimestamp(utc);
        if(utc < from_utc || utc >= until_utc || utc <= previous || (long)utc % seconds != 0 || stamp == "")
        {
            PrintFormat("Invalid %s bar timestamp after converting to UTC.", EnumToString(period));
            success = false;
            break;
        }
        success = FileWrite(output, stamp, DoubleToString(rates[i].open, digits),
                            DoubleToString(rates[i].high, digits), DoubleToString(rates[i].low, digits),
                            DoubleToString(rates[i].close, digits), rates[i].tick_volume) > 0;
        previous = utc;
    }
    ResetLastError();
    FileFlush(output);
    const int error = GetLastError();
    FileClose(output);
    if(error || !success || IsStopped())
    {
        PrintFormat("Export incomplete for %s (terminal error %d).", EnumToString(period), error);
        return false;
    }
    return true;
}

void OnStart()
{
    const long offset = (long)BrokerUtcOffsetMinutes * 60;
    if(FromUtc <= 0 || UntilUtc <= FromUtc || (long)FromUtc % 3600 != 0 || (long)UntilUtc % 3600 != 0 ||
       BrokerUtcOffsetMinutes < -840 || BrokerUtcOffsetMinutes > 840 || BrokerUtcOffsetMinutes % 60 != 0 ||
       (long)FromUtc + offset <= 0 || !ValidPrefix(OutputPrefix))
    {
        Print("Set increasing UTC hour boundaries, a fixed broker offset in whole hours, and a valid file prefix.");
        return;
    }
    if(!TerminalInfoInteger(TERMINAL_CONNECTED) || (long)UntilUtc + offset > (long)TimeTradeServer())
    {
        Print("Connect to the broker and set UntilUtc to an already closed hour.");
        return;
    }
    const string symbol = HistorySymbol == "" ? _Symbol : HistorySymbol;
    long digits = 0, chart_mode = 0;
    if(!SymbolSelect(symbol, true) || !SymbolInfoInteger(symbol, SYMBOL_DIGITS, digits) || digits < 0 || digits > 6)
    {
        PrintFormat("Cannot select %s or its price precision exceeds the mvGP archive format.", symbol);
        return;
    }
    if(!SymbolInfoInteger(symbol, SYMBOL_CHART_MODE, chart_mode) || chart_mode != SYMBOL_CHART_MODE_BID)
    {
        PrintFormat("%s does not provide bid-based chart bars.", symbol);
        return;
    }
    const string minutes = OutputPrefix + "-m1.csv";
    const string hours = OutputPrefix + "-h1.csv";
    if(FileIsExist(minutes) || FileIsExist(hours))
    {
        Print("Choose an unused OutputPrefix.");
        return;
    }
    const string suffix = StringFormat(".%I64d-%I64u.partial", ChartID(), GetTickCount64());
    const string minute_tmp = minutes + suffix;
    const string hour_tmp = hours + suffix;
    bool success = ExportRates(symbol, PERIOD_M1, FromUtc, UntilUtc, offset, (int)digits, minute_tmp) &&
                   ExportRates(symbol, PERIOD_H1, FromUtc, UntilUtc, offset, (int)digits, hour_tmp);
    bool minutes_moved = false;
    if(success)
    {
        minutes_moved = FileMove(minute_tmp, 0, minutes, 0);
        success = minutes_moved && FileMove(hour_tmp, 0, hours, 0);
    }
    if(!success)
    {
        const int error = GetLastError();
        if(minutes_moved)
            FileDelete(minutes);
        FileDelete(minute_tmp);
        FileDelete(hour_tmp);
        PrintFormat("History files were not published (terminal error %d).", error);
        return;
    }
    PrintFormat("Exported %s and %s for %s in MQL5/Files. Price digits %d.", minutes, hours, symbol, (int)digits);
}
